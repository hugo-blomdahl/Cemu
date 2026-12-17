/*
 * Lightweight built-in FTP server for FakeMeter (emulates ftpiiu's /fs/vol/external01 layout).
 */

#include "Cafe/OS/libs/nsysccr/FakeMeterFtp.h"
#include "Cafe/OS/libs/nsysccr/FakeMeterEngine.h"

#include "Common/socket.h"
#include "config/ActiveSettings.h"
#include "config/CemuConfig.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if BOOST_OS_UNIX
#include <arpa/inet.h>
#include <sys/select.h>
#endif

namespace FakeMeterFtp
{
	namespace
	{
		constexpr int kSendFlags =
#if BOOST_OS_LINUX
			MSG_NOSIGNAL;
#else
			0;
#endif

		std::mutex s_state_mutex;
		std::atomic<bool> s_stop_requested{false};
		std::atomic<bool> s_running{false};
		uint16 s_bound_port = 0;
		SOCKET s_listen_sock = INVALID_SOCKET;
		std::thread s_accept_thread;
		std::string s_status_text = "Stopped";

		void CloseSocketSafe(SOCKET& sock)
		{
			if (sock != INVALID_SOCKET)
			{
#if BOOST_OS_WINDOWS
				shutdown(sock, SD_BOTH);
#else
				shutdown(sock, SHUT_RDWR);
#endif
				closesocket(sock);
				sock = INVALID_SOCKET;
			}
		}

		bool SendAll(SOCKET sock, const void* data, size_t len)
		{
			const char* ptr = static_cast<const char*>(data);
			size_t sent = 0;
			while (sent < len)
			{
				int r = send(sock, ptr + sent, static_cast<int>(len - sent), kSendFlags);
				if (r <= 0)
					return false;
				sent += static_cast<size_t>(r);
			}
			return true;
		}

		bool SendLine(SOCKET sock, const std::string& line)
		{
			std::string msg = line + "\r\n";
			return SendAll(sock, msg.data(), msg.size());
		}

		void SetSocketTimeout(SOCKET sock, int timeoutMs)
		{
#if BOOST_OS_WINDOWS
			DWORD tv = static_cast<DWORD>(timeoutMs);
			setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
			setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
			struct timeval tv{};
			tv.tv_sec = timeoutMs / 1000;
			tv.tv_usec = (timeoutMs % 1000) * 1000;
			setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
		}

		// Normalize a virtual FTP path into canonical slash-separated components (never escaping root)
		std::string NormalizeVirtualPath(const std::string& cwd, const std::string& rawArg)
		{
			std::string arg = rawArg;
			while (!arg.empty() && (arg.back() == '\r' || arg.back() == '\n' || arg.back() == ' '))
				arg.pop_back();
			while (!arg.empty() && arg.front() == ' ')
				arg.erase(arg.begin());
			std::replace(arg.begin(), arg.end(), '\\', '/');

			std::string combined;
			if (arg.empty())
				combined = cwd;
			else if (arg.front() == '/')
				combined = arg;
			else
				combined = (cwd == "/" ? "/" : cwd + "/") + arg;

			std::vector<std::string> parts;
			std::stringstream ss(combined);
			std::string token;
			while (std::getline(ss, token, '/'))
			{
				if (token.empty() || token == ".")
					continue;
				if (token == "..")
				{
					if (!parts.empty())
						parts.pop_back();
				}
				else
				{
					parts.push_back(token);
				}
			}

			if (parts.empty())
				return "/";
			std::string out;
			for (const auto& p : parts)
			{
				out.push_back('/');
				out += p;
			}
			return out;
		}

		struct ResolvedPath
		{
			bool isVirtualDir = false;
			std::string virtualChild; // single child directory name for /, /fs, /fs/vol
			bool isReal = false;
			fs::path hostPath;
		};

		// Map /fs/vol/external01/... (and /vol/external01/...) -> <UserData>/sdcard/...
		ResolvedPath ResolveVirtualPath(const std::string& vpath)
		{
			ResolvedPath res{};
			const fs::path sdRoot = ActiveSettings::GetUserDataPath("sdcard");

			if (vpath == "/")
			{
				res.isVirtualDir = true;
				res.virtualChild = "fs";
				return res;
			}
			if (vpath == "/fs")
			{
				res.isVirtualDir = true;
				res.virtualChild = "vol";
				return res;
			}
			if (vpath == "/fs/vol" || vpath == "/vol")
			{
				res.isVirtualDir = true;
				res.virtualChild = "external01";
				return res;
			}

			constexpr std::string_view kPrefix1 = "/fs/vol/external01";
			constexpr std::string_view kPrefix2 = "/vol/external01";

			std::string_view rel;
			if (vpath == kPrefix1)
			{
				res.isReal = true;
				res.hostPath = sdRoot;
				return res;
			}
			if (vpath.size() > kPrefix1.size() && vpath.compare(0, kPrefix1.size(), kPrefix1) == 0 && vpath[kPrefix1.size()] == '/')
			{
				rel = std::string_view(vpath).substr(kPrefix1.size() + 1);
			}
			else if (vpath == kPrefix2)
			{
				res.isReal = true;
				res.hostPath = sdRoot;
				return res;
			}
			else if (vpath.size() > kPrefix2.size() && vpath.compare(0, kPrefix2.size(), kPrefix2) == 0 && vpath[kPrefix2.size()] == '/')
			{
				rel = std::string_view(vpath).substr(kPrefix2.size() + 1);
			}
			else
			{
				return res;
			}

			res.isReal = true;
			res.hostPath = sdRoot / _utf8ToPath(rel);
			return res;
		}

		bool ReadControlLine(SOCKET sock, std::string& buffer, std::string& outLine)
		{
			for (;;)
			{
				size_t nl = buffer.find('\n');
				if (nl != std::string::npos)
				{
					outLine = buffer.substr(0, nl);
					buffer.erase(0, nl + 1);
					if (!outLine.empty() && outLine.back() == '\r')
						outLine.pop_back();
					return true;
				}
				if (buffer.size() > 8192)
					return false;

				char tmp[1024];
				int r = recv(sock, tmp, sizeof(tmp), 0);
				if (r <= 0)
					return false;
				buffer.append(tmp, static_cast<size_t>(r));
			}
		}

		SOCKET AcceptPassiveClient(SOCKET& pasvSock)
		{
			if (pasvSock == INVALID_SOCKET)
				return INVALID_SOCKET;

			fd_set rfds;
			FD_ZERO(&rfds);
			FD_SET(pasvSock, &rfds);
			struct timeval tv{};
			tv.tv_sec = 10;
			tv.tv_usec = 0;

			int sel = select(static_cast<int>(pasvSock) + 1, &rfds, nullptr, nullptr, &tv);
			SOCKET dataSock = INVALID_SOCKET;
			if (sel > 0)
			{
				sockaddr_in addr{};
				socklen_t len = sizeof(addr);
				dataSock = accept(pasvSock, reinterpret_cast<sockaddr*>(&addr), &len);
				if (dataSock != INVALID_SOCKET)
					SetSocketTimeout(dataSock, 15000);
			}
			CloseSocketSafe(pasvSock);
			return dataSock;
		}

		void HandleClient(SOCKET ctrlSock)
		{
			SetSocketTimeout(ctrlSock, 30000);
			SendLine(ctrlSock, "220 Cemu FakeMeter FTP Server ready");

			std::string recvBuf;
			std::string cwd = "/";
			SOCKET pasvSock = INVALID_SOCKET;

			std::string line;
			while (!s_stop_requested.load() && ReadControlLine(ctrlSock, recvBuf, line))
			{
				if (line.empty())
					continue;

				std::string cmd;
				std::string arg;
				size_t sp = line.find(' ');
				if (sp == std::string::npos)
				{
					cmd = line;
				}
				else
				{
					cmd = line.substr(0, sp);
					arg = line.substr(sp + 1);
				}
				std::transform(cmd.begin(), cmd.end(), cmd.begin(),
				               [](unsigned char c) { return static_cast<char>(std::toupper(c)); });

				if (cmd == "USER")
				{
					SendLine(ctrlSock, "230 Anonymous access granted");
				}
				else if (cmd == "PASS")
				{
					SendLine(ctrlSock, "230 Logged in");
				}
				else if (cmd == "SYST")
				{
					SendLine(ctrlSock, "215 UNIX Type: L8");
				}
				else if (cmd == "FEAT")
				{
					SendLine(ctrlSock, "211-Features:\r\n SIZE\r\n211 End");
				}
				else if (cmd == "TYPE")
				{
					SendLine(ctrlSock, "200 Type set");
				}
				else if (cmd == "NOOP")
				{
					SendLine(ctrlSock, "200 OK");
				}
				else if (cmd == "PWD")
				{
					SendLine(ctrlSock, fmt::format("257 \"{}\" is current directory", cwd));
				}
				else if (cmd == "CWD")
				{
					std::string target = NormalizeVirtualPath(cwd, arg);
					auto resolved = ResolveVirtualPath(target);
					std::error_code ec;
					if (resolved.isVirtualDir || (resolved.isReal && fs::exists(resolved.hostPath, ec) && fs::is_directory(resolved.hostPath, ec)))
					{
						cwd = target;
						SendLine(ctrlSock, "250 Directory changed");
					}
					else
					{
						SendLine(ctrlSock, "550 Directory not found");
					}
				}
				else if (cmd == "CDUP")
				{
					cwd = NormalizeVirtualPath(cwd, "..");
					SendLine(ctrlSock, "250 Directory changed");
				}
				else if (cmd == "PASV")
				{
					CloseSocketSafe(pasvSock);
					pasvSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
					if (pasvSock == INVALID_SOCKET)
					{
						SendLine(ctrlSock, "425 Cannot open passive socket");
						continue;
					}

					sockaddr_in bindAddr{};
					bindAddr.sin_family = AF_INET;
					bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
					bindAddr.sin_port = 0;

					if (bind(pasvSock, reinterpret_cast<sockaddr*>(&bindAddr), sizeof(bindAddr)) == SOCKET_ERROR ||
					    listen(pasvSock, 1) == SOCKET_ERROR)
					{
						CloseSocketSafe(pasvSock);
						SendLine(ctrlSock, "425 Cannot bind passive socket");
						continue;
					}

					sockaddr_in pasvAddr{};
					socklen_t pasvLen = sizeof(pasvAddr);
					getsockname(pasvSock, reinterpret_cast<sockaddr*>(&pasvAddr), &pasvLen);
					uint16 pasvPort = ntohs(pasvAddr.sin_port);

					sockaddr_in ctrlAddr{};
					socklen_t ctrlLen = sizeof(ctrlAddr);
					uint8 ip[4] = {0, 0, 0, 0};
					if (getsockname(ctrlSock, reinterpret_cast<sockaddr*>(&ctrlAddr), &ctrlLen) == 0)
					{
						std::memcpy(ip, &ctrlAddr.sin_addr.s_addr, 4);
					}

					SendLine(ctrlSock, fmt::format("227 Entering Passive Mode ({},{},{},{},{},{})",
					                               ip[0], ip[1], ip[2], ip[3],
					                               (pasvPort >> 8) & 0xFF, pasvPort & 0xFF));
				}
				else if (cmd == "LIST" || cmd == "NLST")
				{
					// Strip optional flags like -la
					std::string listArg = arg;
					if (!listArg.empty() && listArg.front() == '-')
					{
						size_t s = listArg.find(' ');
						listArg = (s == std::string::npos) ? "" : listArg.substr(s + 1);
					}
					std::string target = NormalizeVirtualPath(cwd, listArg);
					auto resolved = ResolveVirtualPath(target);

					std::error_code ec;
					if (!resolved.isVirtualDir && !(resolved.isReal && fs::exists(resolved.hostPath, ec)))
					{
						CloseSocketSafe(pasvSock);
						SendLine(ctrlSock, "550 Path not found");
						continue;
					}

					if (pasvSock == INVALID_SOCKET)
					{
						SendLine(ctrlSock, "425 Use PASV first");
						continue;
					}

					SendLine(ctrlSock, "150 Opening data connection");
					SOCKET dataSock = AcceptPassiveClient(pasvSock);
					if (dataSock == INVALID_SOCKET)
					{
						SendLine(ctrlSock, "425 Failed to establish data connection");
						continue;
					}

					std::string listing;
					if (resolved.isVirtualDir)
					{
						if (cmd == "NLST")
							listing += resolved.virtualChild + "\r\n";
						else
							listing += fmt::format("drwxr-xr-x 1 cemu cemu 0 Jan 01 00:00 {}\r\n", resolved.virtualChild);
					}
					else if (fs::is_directory(resolved.hostPath, ec))
					{
						for (const auto& entry : fs::directory_iterator(resolved.hostPath, ec))
						{
							std::string name = entry.path().filename().string();
							if (name.ends_with(".tmp") || name.ends_with(".ftp_tmp"))
								continue;
							std::error_code e2;
							bool isDir = entry.is_directory(e2);
							uint64 fsize = isDir ? 0 : entry.file_size(e2);
							if (cmd == "NLST")
								listing += name + "\r\n";
							else if (isDir)
								listing += fmt::format("drwxr-xr-x 1 cemu cemu 0 Jan 01 00:00 {}\r\n", name);
							else
								listing += fmt::format("-rw-r--r-- 1 cemu cemu {} Jan 01 00:00 {}\r\n", fsize, name);
						}
					}
					else
					{
						std::string name = resolved.hostPath.filename().string();
						uint64 fsize = fs::file_size(resolved.hostPath, ec);
						if (cmd == "NLST")
							listing += name + "\r\n";
						else
							listing += fmt::format("-rw-r--r-- 1 cemu cemu {} Jan 01 00:00 {}\r\n", fsize, name);
					}

					if (!listing.empty())
						SendAll(dataSock, listing.data(), listing.size());
					CloseSocketSafe(dataSock);
					SendLine(ctrlSock, "226 Transfer complete");
				}
				else if (cmd == "SIZE")
				{
					std::string target = NormalizeVirtualPath(cwd, arg);
					auto resolved = ResolveVirtualPath(target);
					std::error_code ec;
					if (resolved.isReal && fs::exists(resolved.hostPath, ec) && fs::is_regular_file(resolved.hostPath, ec))
					{
						uint64 sz = fs::file_size(resolved.hostPath, ec);
						SendLine(ctrlSock, fmt::format("213 {}", sz));
					}
					else
					{
						SendLine(ctrlSock, "550 File not found");
					}
				}
				else if (cmd == "RETR")
				{
					std::string target = NormalizeVirtualPath(cwd, arg);
					auto resolved = ResolveVirtualPath(target);
					std::error_code ec;
					if (!resolved.isReal || !fs::exists(resolved.hostPath, ec) || !fs::is_regular_file(resolved.hostPath, ec))
					{
						CloseSocketSafe(pasvSock);
						SendLine(ctrlSock, "550 File not found");
						continue;
					}

					if (pasvSock == INVALID_SOCKET)
					{
						SendLine(ctrlSock, "425 Use PASV first");
						continue;
					}

					std::ifstream f(resolved.hostPath, std::ios::binary);
					if (!f.is_open())
					{
						CloseSocketSafe(pasvSock);
						SendLine(ctrlSock, "550 Cannot open file");
						continue;
					}

					SendLine(ctrlSock, "150 Opening binary data connection");
					SOCKET dataSock = AcceptPassiveClient(pasvSock);
					if (dataSock == INVALID_SOCKET)
					{
						SendLine(ctrlSock, "425 Failed to establish data connection");
						continue;
					}

					char buf[8192];
					while (f.good())
					{
						f.read(buf, sizeof(buf));
						std::streamsize n = f.gcount();
						if (n <= 0)
							break;
						if (!SendAll(dataSock, buf, static_cast<size_t>(n)))
							break; // client closed early (e.g., FtpClient.head())
					}

					CloseSocketSafe(dataSock);
					SendLine(ctrlSock, "226 Transfer complete");
				}
				else if (cmd == "STOR")
				{
					std::string target = NormalizeVirtualPath(cwd, arg);
					auto resolved = ResolveVirtualPath(target);
					if (!resolved.isReal)
					{
						CloseSocketSafe(pasvSock);
						SendLine(ctrlSock, "550 Invalid upload path");
						continue;
					}

					if (pasvSock == INVALID_SOCKET)
					{
						SendLine(ctrlSock, "425 Use PASV first");
						continue;
					}

					std::error_code ec;
					if (resolved.hostPath.has_parent_path())
						fs::create_directories(resolved.hostPath.parent_path(), ec);

					fs::path tmpPath = resolved.hostPath;
					tmpPath += ".ftp_tmp";

					std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
					if (!f.is_open())
					{
						CloseSocketSafe(pasvSock);
						SendLine(ctrlSock, "550 Cannot create file");
						continue;
					}

					SendLine(ctrlSock, "150 Opening binary data connection");
					SOCKET dataSock = AcceptPassiveClient(pasvSock);
					if (dataSock == INVALID_SOCKET)
					{
						f.close();
						fs::remove(tmpPath, ec);
						SendLine(ctrlSock, "425 Failed to establish data connection");
						continue;
					}

					char buf[8192];
					bool writeOk = true;
					for (;;)
					{
						int r = recv(dataSock, buf, sizeof(buf), 0);
						if (r <= 0)
							break;
						f.write(buf, r);
						if (!f.good())
						{
							writeOk = false;
							break;
						}
					}
					CloseSocketSafe(dataSock);
					f.flush();
					f.close();

					if (!writeOk)
					{
						fs::remove(tmpPath, ec);
						SendLine(ctrlSock, "451 Write error");
						continue;
					}

					fs::rename(tmpPath, resolved.hostPath, ec);
					if (ec)
					{
						fs::remove(resolved.hostPath, ec);
						ec.clear();
						fs::rename(tmpPath, resolved.hostPath, ec);
					}
					if (ec)
					{
						fs::remove(tmpPath, ec);
						SendLine(ctrlSock, "451 Failed to finalize file");
						continue;
					}

					cemuLog_log(LogType::InputAPI, "[FakeMeterFTP] Stored {}", target);
					SendLine(ctrlSock, "226 Transfer complete");
				}
				else if (cmd == "MKD" || cmd == "XMKD")
				{
					std::string target = NormalizeVirtualPath(cwd, arg);
					auto resolved = ResolveVirtualPath(target);
					std::error_code ec;
					if (resolved.isReal && fs::create_directories(resolved.hostPath, ec))
						SendLine(ctrlSock, fmt::format("257 \"{}\" created", target));
					else if (resolved.isReal && fs::is_directory(resolved.hostPath, ec))
						SendLine(ctrlSock, fmt::format("257 \"{}\" exists", target));
					else
						SendLine(ctrlSock, "550 Cannot create directory");
				}
				else if (cmd == "DELE")
				{
					std::string target = NormalizeVirtualPath(cwd, arg);
					auto resolved = ResolveVirtualPath(target);
					std::error_code ec;
					if (resolved.isReal && fs::remove(resolved.hostPath, ec))
						SendLine(ctrlSock, "250 File deleted");
					else
						SendLine(ctrlSock, "550 Cannot delete file");
				}
				else if (cmd == "QUIT")
				{
					SendLine(ctrlSock, "221 Goodbye");
					break;
				}
				else
				{
					SendLine(ctrlSock, "502 Command not implemented");
				}
			}

			CloseSocketSafe(pasvSock);
			CloseSocketSafe(ctrlSock);
		}

		void AcceptLoop(SOCKET listenSock)
		{
			while (!s_stop_requested.load())
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(listenSock, &rfds);
				struct timeval tv{};
				tv.tv_sec = 0;
				tv.tv_usec = 250000;

				int sel = select(static_cast<int>(listenSock) + 1, &rfds, nullptr, nullptr, &tv);
				if (sel <= 0)
					continue;

				sockaddr_in clientAddr{};
				socklen_t clientLen = sizeof(clientAddr);
				SOCKET clientSock = accept(listenSock, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
				if (clientSock == INVALID_SOCKET)
					continue;

				std::thread([clientSock]() {
					HandleClient(clientSock);
				}).detach();
			}
		}

		void StopLocked()
		{
			s_stop_requested.store(true);
			CloseSocketSafe(s_listen_sock);
			if (s_accept_thread.joinable())
				s_accept_thread.join();
			s_running.store(false);
			s_bound_port = 0;
			s_status_text = "Stopped";
		}

		void StartLocked(uint16 port)
		{
			FakeMeter::EnsureFtpRootInitialized();

			SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (sock == INVALID_SOCKET)
			{
				s_status_text = fmt::format("Failed to create socket on port {}", port);
				cemuLog_log(LogType::Force, "[FakeMeterFTP] {}", s_status_text);
				return;
			}

			int opt = 1;
			setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_addr.s_addr = htonl(INADDR_ANY);
			addr.sin_port = htons(port);

			if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR)
			{
				int err = GETLASTERR;
				CloseSocketSafe(sock);
#if BOOST_OS_UNIX
				if (err == EACCES && port < 1024)
					s_status_text = fmt::format("Permission denied binding port {} (run: sudo sysctl -w net.ipv4.ip_unprivileged_port_start=21)", port);
				else
					s_status_text = fmt::format("Failed to bind port {} (errno={})", port, err);
#else
				s_status_text = fmt::format("Failed to bind port {} (err={})", port, err);
#endif
				cemuLog_log(LogType::Force, "[FakeMeterFTP] {}", s_status_text);
				return;
			}

			if (listen(sock, 8) == SOCKET_ERROR)
			{
				int err = GETLASTERR;
				CloseSocketSafe(sock);
				s_status_text = fmt::format("Failed to listen on port {} (err={})", port, err);
				cemuLog_log(LogType::Force, "[FakeMeterFTP] {}", s_status_text);
				return;
			}

			s_stop_requested.store(false);
			s_listen_sock = sock;
			s_bound_port = port;
			s_running.store(true);
			s_status_text = fmt::format("Listening on port {}", port);
			cemuLog_log(LogType::Force, "[FakeMeterFTP] {}", s_status_text);

			s_accept_thread = std::thread(AcceptLoop, sock);
		}
	} // namespace

	void UpdateFromConfig()
	{
		std::lock_guard<std::mutex> lock(s_state_mutex);
		const bool wantEnabled = GetConfig().fake_meter.ftp_enabled.GetValue();
		const uint16 wantPort = GetConfig().fake_meter.ftp_port.GetValue();

		if (!wantEnabled)
		{
			if (s_running.load() || s_listen_sock != INVALID_SOCKET)
				StopLocked();
			else
				s_status_text = "Stopped";
			return;
		}

		if (s_running.load() && s_bound_port == wantPort)
			return;

		StopLocked();
		StartLocked(wantPort);
	}

	void Stop()
	{
		std::lock_guard<std::mutex> lock(s_state_mutex);
		StopLocked();
	}

	bool IsRunning()
	{
		return s_running.load();
	}

	uint16 GetBoundPort()
	{
		std::lock_guard<std::mutex> lock(s_state_mutex);
		return s_bound_port;
	}

	std::string GetStatusText()
	{
		std::lock_guard<std::mutex> lock(s_state_mutex);
		return s_status_text;
	}
}
