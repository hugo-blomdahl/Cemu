/*
 * Cemu HLE integration for FakeMeter (virtual Wii Fit Meter).
 * Ported from https://github.com/Neverends4/FakeMeter (MIT License).
 */

#include "Cafe/OS/libs/nsysccr/FakeMeterEngine.h"
#include "Cafe/OS/libs/nsysccr/FakeMeterInternal.h"

#include "Cafe/Account/Account.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Latte/Core/LatteOverlay.h"
#include "config/ActiveSettings.h"
#include "config/CemuConfig.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace FakeMeter
{
	namespace
	{
		constexpr uint64_t kWiiFitUTitles[] = {
			0x0005000010102200ULL, // JPN
			0x0005000010102300ULL, // USA
			0x0005000010102400ULL, // EUR
		};

		bool IsWiiFitUTitle(uint64_t titleId)
		{
			for (uint64_t t : kWiiFitUTitles)
			{
				if (titleId == t)
					return true;
			}
			return false;
		}

		enum : uint8_t
		{
			CCR_IRDA_COMMAND_CONNECT = 0,
			CCR_IRDA_COMMAND_SEND = 1,
			CCR_IRDA_COMMAND_RECEIVE = 2,
			CCR_IRDA_COMMAND_DISCONNECT = 3,
		};

#pragma pack(push, 1)
		struct CCRCDCIrdaConnectReply
		{
			uint8_t result;
		};

		struct CCRCDCIrdaSendRequest
		{
			uint8_t command;
			uint16be size;
			uint8_t data[1];
		};

		struct CCRCDCIrdaSendReply
		{
			uint8_t result;
		};

		struct CCRCDCIrdaReceiveReply
		{
			uint8_t result;
			uint16be size;
			uint8_t data[1];
		};

		struct CCRCDCIrdaDisconnectReply
		{
			uint8_t result;
		};
#pragma pack(pop)

		static_assert(offsetof(CCRCDCIrdaSendRequest, size) == 0x1);
		static_assert(offsetof(CCRCDCIrdaSendRequest, data) == 0x3);
		static_assert(offsetof(CCRCDCIrdaReceiveReply, size) == 0x1);
		static_assert(offsetof(CCRCDCIrdaReceiveReply, data) == 0x3);

		std::atomic<bool> s_active{false};
		std::atomic<bool> s_initialized{false};
		std::atomic<bool> s_gate_latch{false};
		uint64_t s_active_title{0};
		uint32_t s_account{0};
		std::mutex s_io_mutex;
		std::mutex s_setup_mutex;

		fs::path GetSdRoot()
		{
			return ActiveSettings::GetUserDataPath("sdcard");
		}

		fs::path ResolveSdPath(const char* rel)
		{
			std::string r = rel ? rel : "";
			while (!r.empty() && (r.front() == '/' || r.front() == '\\'))
				r.erase(r.begin());
			return GetSdRoot() / _utf8ToPath(r);
		}

		uint32_t ReadBE32(const uint8_t* p)
		{
			return (static_cast<uint32_t>(p[0]) << 24) |
			       (static_cast<uint32_t>(p[1]) << 16) |
			       (static_cast<uint32_t>(p[2]) << 8) |
			       static_cast<uint32_t>(p[3]);
		}

		bool GetFileMtimeSeconds(const fs::path& p, uint64_t* outMtime)
		{
			std::error_code ec;
			auto ftime = fs::last_write_time(p, ec);
			if (ec)
				return false;
			auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
				ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
			auto secs = std::chrono::duration_cast<std::chrono::seconds>(sctp.time_since_epoch()).count();
			if (secs < 0)
				secs = 0;
			*outMtime = static_cast<uint64_t>(secs);
			return true;
		}

		bool ReadHostFile(const fs::path& p, void* buf, uint32_t cap, uint32_t* outLen)
		{
			std::ifstream f(p, std::ios::binary);
			if (!f.is_open())
				return false;
			f.read(static_cast<char*>(buf), static_cast<std::streamsize>(cap));
			std::streamsize n = f.gcount();
			if (n <= 0)
				return false;
			if (outLen)
				*outLen = static_cast<uint32_t>(n);
			return true;
		}

		fs::path FindCaseInsensitiveChild(const fs::path& dir, const std::string& targetLower)
		{
			std::error_code ec;
			if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec))
				return {};
			for (const auto& entry : fs::directory_iterator(dir, ec))
			{
				std::string name = entry.path().filename().string();
				std::string lower = name;
				std::transform(lower.begin(), lower.end(), lower.begin(),
				               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				if (lower == targetLower)
					return entry.path();
			}
			return {};
		}

		fs::path LocateStep0Path(uint32_t titleHi, uint32_t titleLo, uint32_t account)
		{
			const fs::path saveBase = ActiveSettings::GetMlcPath("usr/save");
			const std::string hiLower = fmt::format("{:08x}", titleHi);
			const std::string loLower = fmt::format("{:08x}", titleLo);
			const std::string accLower = fmt::format("{:08x}", account);

			fs::path hiDir = saveBase / hiLower;
			std::error_code ec;
			if (!fs::exists(hiDir, ec))
				hiDir = FindCaseInsensitiveChild(saveBase, hiLower);
			if (hiDir.empty())
				return {};

			fs::path loDir = hiDir / loLower;
			if (!fs::exists(loDir, ec))
				loDir = FindCaseInsensitiveChild(hiDir, loLower);
			if (loDir.empty())
				return {};

			fs::path userDir = loDir / "user";
			if (!fs::exists(userDir, ec))
				userDir = FindCaseInsensitiveChild(loDir, "user");
			if (userDir.empty())
				return {};

			fs::path accDir = userDir / accLower;
			if (!fs::exists(accDir, ec))
				accDir = FindCaseInsensitiveChild(userDir, accLower);
			if (accDir.empty())
				return {};

			fs::path step0 = accDir / "Step0.dat";
			if (fs::exists(step0, ec))
				return step0;
			return FindCaseInsensitiveChild(accDir, "step0.dat");
		}

		std::vector<uint32_t> CollectCandidateAccounts()
		{
			std::set<uint32_t> ids;
			if (uint32_t active = ActiveSettings::GetPersistentId(); active != 0)
				ids.insert(active);
			for (const auto& acc : Account::GetAccounts())
			{
				if (acc.GetPersistentId() != 0)
					ids.insert(acc.GetPersistentId());
			}
			for (uint32_t a = 0x80000001u; a <= 0x8000000Fu; ++a)
				ids.insert(a);

			// Also include any existing uXXXXXXXX dirs on sdcard
			std::error_code ec;
			fs::path usersDir = ResolveSdPath(Internal::FM_DIR) / "users";
			if (fs::exists(usersDir, ec) && fs::is_directory(usersDir, ec))
			{
				for (const auto& entry : fs::directory_iterator(usersDir, ec))
				{
					std::string name = entry.path().filename().string();
					if (name.size() == 9 && (name[0] == 'u' || name[0] == 'U'))
					{
						try
						{
							uint32_t id = static_cast<uint32_t>(std::stoul(name.substr(1), nullptr, 16));
							if (id != 0)
								ids.insert(id);
						}
						catch (...) {}
					}
				}
			}

			return std::vector<uint32_t>(ids.begin(), ids.end());
		}

		bool TryReadStep0(uint32_t titleHi, uint32_t titleLo, uint32_t account, Internal::fm_route_info* out)
		{
			fs::path step0Path = LocateStep0Path(titleHi, titleLo, account);
			if (step0Path.empty())
				return false;

			uint8_t step0[0x100]{};
			uint32_t len = 0;
			if (!ReadHostFile(step0Path, step0, sizeof(step0), &len) || len < 0x4B)
				return false;
			if (std::memcmp(step0, "STEP000", 7) != 0)
				return false;

			out->save_data_id = ReadBE32(step0 + 0x3B);
			out->samuid = ReadBE32(step0 + 0x47);
			out->paired_flag = (step0[0x40] != 0 || step0[0x41] != 0);
			out->samu_registered = out->paired_flag;
			out->step0_found = true;

			out->x90_present = false;
			if (len >= 0xD0)
			{
				for (uint32_t i = 0x90; i < 0xD0; ++i)
				{
					if (step0[i])
					{
						out->x90_present = true;
						break;
					}
				}
			}

			out->step0_mtime = 0;
			GetFileMtimeSeconds(step0Path, &out->step0_mtime);

			int k = 0;
			for (int i = 0; i < 10; ++i)
			{
				uint16_t c = static_cast<uint16_t>((step0[0x0C + 2 * i] << 8) | step0[0x0D + 2 * i]);
				if (c == 0)
					break;
				out->mii_name[k++] = (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '?';
			}
			out->mii_name[k] = 0;
			return true;
		}

		void EvalPairState(const std::string& sdBaseRel, Internal::fm_route_info* ri)
		{
			ri->ids_valid = false;
			ri->stale_pair = false;

			fs::path idsPath = ResolveSdPath((sdBaseRel + "/ids.bin").c_str());
			uint8_t ids[9]{};
			uint32_t n = 0;
			ri->ids_valid = ReadHostFile(idsPath, ids, sizeof(ids), &n) && n == 9 &&
			                !(ReadBE32(ids) == 0xFFFFFFFFu && ReadBE32(ids + 4) == 0xFFFFFFFFu);

			if (ri->paired_flag)
			{
				ri->stale_pair = false;
				return;
			}
			if (!ri->ids_valid)
				return;
			if (ri->x90_present)
				return;

			uint64_t idsMtime = 0;
			if (!GetFileMtimeSeconds(idsPath, &idsMtime) || !ri->step0_mtime)
				return;
			if (ri->step0_mtime > idsMtime + 300)
			{
				ri->stale_pair = true;
				Internal::fm_log("route: flag=0, Step0 rewritten after pairing, records wiped -> stale");
			}
		}

		void WriteCurrentTxt(const Internal::fm_route_info* ri, uint32_t fallbackAccount, uint32_t fallbackTitleLo)
		{
			char buf[256];
			if (ri && ri->step0_found)
			{
				std::snprintf(buf, sizeof(buf),
				              "account_id=%08X\n"
				              "save_data_id=%u\n"
				              "save_data_id_hex=%08X\n"
				              "samu_registered=%d\n"
				              "title=%08X\n",
				              ri->account_id, ri->save_data_id, ri->save_data_id,
				              static_cast<int>(ri->samu_registered), ri->title_lo);
			}
			else
			{
				std::snprintf(buf, sizeof(buf),
				              "account_id=%08X\n"
				              "save_data_id=0\n"
				              "save_data_id_hex=00000000\n"
				              "samu_registered=0\n"
				              "title=%08X\n",
				              fallbackAccount, fallbackTitleLo);
			}
			Internal::fm_io_write("wiiu/fake_meter/current.txt", buf, static_cast<uint32_t>(std::strlen(buf)), false);
		}

		// saveDataID -> account map
		struct IdMapEntry
		{
			uint32_t save_id;
			uint32_t account;
			int state;
		};
		constexpr int FM_IDMAP_MAX = 32;
		IdMapEntry s_idmap[FM_IDMAP_MAX]{};
		int s_idmap_n = 0;

		void RetryRouteIfNeeded()
		{
			if (!s_active.load() || Internal::meter_route_ready())
				return;

			Internal::fm_route_info ri{};
			if (!Internal::fm_route_probe(&ri))
				return;

			char profile[96];
			std::snprintf(profile, sizeof(profile), "%s/users/u%08X", Internal::FM_DIR, ri.account_id);
			Internal::fm_io_mkdir(profile);
			Internal::meter_set_profile(profile, &ri);
			WriteCurrentTxt(&ri, ri.account_id, ri.title_lo);
			Internal::meter_init();
			s_account = ri.account_id;
		}
	} // namespace

	namespace Internal
	{
		void fm_io_reset() {}

		bool fm_io_read(const char* rel, void* buf, uint32_t cap, uint32_t* out_len)
		{
			std::lock_guard<std::mutex> lock(s_io_mutex);
			return ReadHostFile(ResolveSdPath(rel), buf, cap, out_len);
		}

		bool fm_io_write(const char* rel, const void* buf, uint32_t len, bool append)
		{
			std::lock_guard<std::mutex> lock(s_io_mutex);
			fs::path p = ResolveSdPath(rel);
			std::error_code ec;
			if (p.has_parent_path())
				fs::create_directories(p.parent_path(), ec);

			if (append)
			{
				std::ofstream f(p, std::ios::binary | std::ios::app);
				if (!f.is_open())
					return false;
				f.write(static_cast<const char*>(buf), static_cast<std::streamsize>(len));
				return f.good();
			}

			// Atomic write via temp file + rename so FTP/meter never observe partial files
			fs::path tmp = p;
			tmp += ".tmp";
			{
				std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
				if (!f.is_open())
					return false;
				if (len > 0)
					f.write(static_cast<const char*>(buf), static_cast<std::streamsize>(len));
				f.flush();
				if (!f.good())
					return false;
			}
			fs::rename(tmp, p, ec);
			if (ec)
			{
				// Fallback if rename over existing file fails on Windows
				fs::remove(p, ec);
				ec.clear();
				fs::rename(tmp, p, ec);
				if (ec)
				{
					fs::remove(tmp, ec);
					return false;
				}
			}
			return true;
		}

		bool fm_io_mkdir(const char* rel)
		{
			std::lock_guard<std::mutex> lock(s_io_mutex);
			std::error_code ec;
			fs::create_directories(ResolveSdPath(rel), ec);
			return !ec;
		}

		bool fm_io_remove(const char* rel)
		{
			std::lock_guard<std::mutex> lock(s_io_mutex);
			std::error_code ec;
			return fs::remove(ResolveSdPath(rel), ec);
		}

		void fm_log(const char* msg)
		{
			if (!msg)
				return;
			cemuLog_log(LogType::InputAPI, "[FakeMeter] {}", msg);
			std::string line(msg);
			line.push_back('\n');
			fm_io_write("wiiu/fake_meter/fakemeter.log", line.data(), static_cast<uint32_t>(line.size()), true);
		}

		void fm_log_u(const char* tag, uint32_t value)
		{
			char buf[160];
			std::snprintf(buf, sizeof(buf), "%s%u", tag ? tag : "", static_cast<unsigned>(value));
			fm_log(buf);
		}

		void fm_overlay_init() {}

		void fm_overlay_text(const char* text)
		{
			if (!text || !text[0])
				return;
			cemuLog_log(LogType::Force, "[FakeMeter] {}", text);
			LatteOverlay_pushNotification(fmt::format("Fit Meter: {}", text), 3500);
		}

		void fm_overlay_blank() {}

		bool fm_day_abs() { return true; }
		int fm_lang() { return 0; }
		void fm_capture_pt_reset_rejects() {}

		bool fm_route_probe(fm_route_info* out)
		{
			if (!out)
				return false;
			std::memset(out, 0, sizeof(*out));

			uint32_t account = ActiveSettings::GetPersistentId();
			if (!account)
			{
				const auto& accounts = Account::GetAccounts();
				if (!accounts.empty())
					account = accounts.front().GetPersistentId();
			}
			if (!account)
				return false;

			uint64_t title = s_active_title ? s_active_title : CafeSystem::GetForegroundTitleId();
			out->title_hi = static_cast<uint32_t>(title >> 32);
			out->title_lo = static_cast<uint32_t>(title & 0xFFFFFFFFu);
			out->account_id = account;

			if (!TryReadStep0(out->title_hi, out->title_lo, account, out))
			{
				fm_log("route: Step0.dat not found yet for active account");
				return false;
			}

			EvalPairState(fmt::format("{}/users/u{:08X}", FM_DIR, account), out);
			return true;
		}

		bool fm_route_probe_one(uint32_t account, fm_route_info* out)
		{
			if (!out || !account)
				return false;
			std::memset(out, 0, sizeof(*out));

			uint64_t title = s_active_title ? s_active_title : CafeSystem::GetForegroundTitleId();
			out->title_hi = static_cast<uint32_t>(title >> 32);
			out->title_lo = static_cast<uint32_t>(title & 0xFFFFFFFFu);
			out->account_id = account;

			if (!TryReadStep0(out->title_hi, out->title_lo, account, out))
				return false;

			EvalPairState(fmt::format("{}/users/u{:08X}", FM_DIR, account), out);
			return true;
		}

		int fm_route_stale_accounts(uint32_t* out, int max)
		{
			if (!out || max <= 0)
				return 0;

			uint64_t title = s_active_title ? s_active_title : CafeSystem::GetForegroundTitleId();
			uint32_t thi = static_cast<uint32_t>(title >> 32);
			uint32_t tlo = static_cast<uint32_t>(title & 0xFFFFFFFFu);

			uint32_t missing[16]{};
			int n = 0;
			int n_missing = 0;
			int readable = 0;

			for (uint32_t account : CollectCandidateAccounts())
			{
				std::string base = fmt::format("{}/users/u{:08X}", FM_DIR, account);
				uint8_t ids[9]{};
				uint32_t ilen = 0;
				if (!fm_io_read((base + "/ids.bin").c_str(), ids, sizeof(ids), &ilen) || ilen != 9)
					continue;
				if (ReadBE32(ids) == 0xFFFFFFFFu && ReadBE32(ids + 4) == 0xFFFFFFFFu)
					continue;

				fm_route_info tmp{};
				if (!TryReadStep0(thi, tlo, account, &tmp))
				{
					if (n_missing < 16)
						missing[n_missing++] = account;
					continue;
				}
				readable++;
				EvalPairState(base, &tmp);
				if (tmp.stale_pair && n < max)
					out[n++] = account;
			}

			if (readable > 0)
			{
				for (int i = 0; i < n_missing && n < max; ++i)
					out[n++] = missing[i];
			}
			return n;
		}

		void fm_route_write_states()
		{
			uint64_t title = s_active_title ? s_active_title : CafeSystem::GetForegroundTitleId();
			uint32_t thi = static_cast<uint32_t>(title >> 32);
			uint32_t tlo = static_cast<uint32_t>(title & 0xFFFFFFFFu);

			// Clean up placeholder u00000000 dir if present
			{
				std::error_code ec;
				fs::remove_all(ResolveSdPath("wiiu/fake_meter/users/u00000000"), ec);
			}

			for (uint32_t account : CollectCandidateAccounts())
			{
				std::string base = fmt::format("{}/users/u{:08X}", FM_DIR, account);
				fm_route_info tmp{};
				if (!TryReadStep0(thi, tlo, account, &tmp))
					continue;

				EvalPairState(base, &tmp);
				uint8_t state = 0;
				if (tmp.paired_flag)
					state = tmp.ids_valid ? 2 : 0; // Cemu has no physical IR meter
				else if (tmp.ids_valid)
					state = tmp.stale_pair ? 0 : 2;
				else
					state = 0;

				fm_io_mkdir(base.c_str());
				fm_io_write((base + "/pairstate.bin").c_str(), &state, 1, false);

				if (tmp.save_data_id)
					fm_route_idmap_update(account, tmp.save_data_id, static_cast<int>(state));
			}
		}

		bool fm_route_find_by_saveid(uint32_t save_id, uint32_t* out_account)
		{
			for (int i = 0; i < s_idmap_n; ++i)
			{
				if (s_idmap[i].save_id == save_id)
				{
					if (out_account)
						*out_account = s_idmap[i].account;
					return true;
				}
			}
			return false;
		}

		int fm_route_pairstate(uint32_t account)
		{
			for (int i = 0; i < s_idmap_n; ++i)
			{
				if (s_idmap[i].account == account)
					return s_idmap[i].state;
			}
			return -1;
		}

		void fm_route_idmap_update(uint32_t account, uint32_t save_id, int state)
		{
			if (!account || !save_id)
				return;
			for (int i = 0; i < s_idmap_n; ++i)
			{
				if (s_idmap[i].account == account || s_idmap[i].save_id == save_id)
				{
					s_idmap[i].account = account;
					s_idmap[i].save_id = save_id;
					s_idmap[i].state = state;
					return;
				}
			}
			if (s_idmap_n < FM_IDMAP_MAX)
			{
				s_idmap[s_idmap_n].account = account;
				s_idmap[s_idmap_n].save_id = save_id;
				s_idmap[s_idmap_n].state = state;
				s_idmap_n++;
			}
		}
	} // namespace Internal

	void EnsureFtpRootInitialized()
	{
		Internal::fm_io_mkdir("wiiu");
		Internal::fm_io_mkdir(Internal::FM_DIR);
		Internal::fm_io_mkdir("wiiu/fake_meter/users");

		uint32_t activeAcc = ActiveSettings::GetPersistentId();
		if (activeAcc != 0)
		{
			std::string userDir = fmt::format("{}/users/u{:08X}", Internal::FM_DIR, activeAcc);
			Internal::fm_io_mkdir(userDir.c_str());

			// If no game is currently active, try to populate current.txt from any existing Wii Fit U save
			if (!s_active.load())
			{
				Internal::fm_route_info ri{};
				bool found = false;
				for (uint64_t tid : kWiiFitUTitles)
				{
					uint32_t thi = static_cast<uint32_t>(tid >> 32);
					uint32_t tlo = static_cast<uint32_t>(tid & 0xFFFFFFFFu);
					if (TryReadStep0(thi, tlo, activeAcc, &ri))
					{
						ri.account_id = activeAcc;
						ri.title_hi = thi;
						ri.title_lo = tlo;
						EvalPairState(userDir, &ri);
						found = true;
						break;
					}
				}
				if (!fs::exists(ResolveSdPath("wiiu/fake_meter/current.txt")) || found)
				{
					WriteCurrentTxt(found ? &ri : nullptr, activeAcc, found ? ri.title_lo : 0x10102400u);
				}
			}
		}
	}

	void OnGameStart(uint64 titleId)
	{
		std::lock_guard<std::mutex> lock(s_setup_mutex);
		if (!IsWiiFitUTitle(titleId))
		{
			s_active.store(false);
			s_initialized.store(false);
			s_active_title = 0;
			return;
		}
		if (s_initialized.load() && s_active_title == titleId)
			return;

		s_active_title = titleId;
		s_active.store(true);
		s_initialized.store(true);
		s_gate_latch.store(false);
		s_idmap_n = 0;

		Internal::fm_io_reset();
		Internal::fm_io_mkdir("wiiu");
		Internal::fm_io_mkdir(Internal::FM_DIR);
		Internal::fm_io_mkdir("wiiu/fake_meter/users");

		Internal::fm_route_info ri{};
		bool routed = Internal::fm_route_probe(&ri);
		uint32_t acc = routed ? ri.account_id : ActiveSettings::GetPersistentId();
		if (!acc)
			acc = 0x80000001u;

		char profile[96];
		std::snprintf(profile, sizeof(profile), "%s/users/u%08X", Internal::FM_DIR, acc);
		Internal::fm_io_mkdir(profile);

		if (!routed)
		{
			std::memset(&ri, 0, sizeof(ri));
			ri.account_id = acc;
			ri.title_hi = static_cast<uint32_t>(titleId >> 32);
			ri.title_lo = static_cast<uint32_t>(titleId & 0xFFFFFFFFu);
		}

		Internal::meter_set_profile(profile, &ri);
		WriteCurrentTxt(routed ? &ri : nullptr, acc, static_cast<uint32_t>(titleId & 0xFFFFFFFFu));
		Internal::meter_init();
		s_account = acc;
		Internal::fm_route_write_states();

		cemuLog_log(LogType::Force, "[FakeMeter] Initialized for title {:016x}, account {:08X} (enabled={})",
		            titleId, acc, GetConfig().fake_meter.enabled.GetValue());
	}

	void OnGameStop()
	{
		std::lock_guard<std::mutex> lock(s_setup_mutex);
		if (!s_initialized.load())
			return;

		Internal::meter_on_disconnect();
		Internal::meter_check_on_exit();
		Internal::fm_overlay_blank();
		Internal::fm_log("=== app ends ===");

		s_active.store(false);
		s_initialized.store(false);
		s_gate_latch.store(false);
		s_active_title = 0;
	}

	bool IsActive()
	{
		return s_active.load();
	}

	bool IsEnabled()
	{
		return s_active.load() && GetConfig().fake_meter.enabled.GetValue();
	}

	sint32 HandleIrdaControl(uint32 dest, void* request, uint32 requestSize, void* response, uint32 responseSize)
	{
		if (!request || !response || requestSize < 1)
			return -1;

		uint8_t cmd = *static_cast<const uint8_t*>(request);
		cemuLog_log(LogType::InputAPI, "[FakeMeter] CCRCDCPerIrdaControl(dest={}, cmd={}, reqSize={}, respSize={}, enabled={})",
		            dest, cmd, requestSize, responseSize, IsEnabled());

		// Re-evaluate gate at CONNECT, hold latch until DISCONNECT
		bool gate = (cmd == CCR_IRDA_COMMAND_CONNECT) ? IsEnabled() : s_gate_latch.load();
		if (!gate)
		{
			if (cmd == CCR_IRDA_COMMAND_RECEIVE && responseSize >= 3)
			{
				auto* rep = static_cast<CCRCDCIrdaReceiveReply*>(response);
				rep->result = 1;
				rep->size = 0;
				return 0;
			}
			if (responseSize >= 1)
				*static_cast<uint8_t*>(response) = 1;
			return -1;
		}

		switch (cmd)
		{
		case CCR_IRDA_COMMAND_CONNECT:
		{
			auto* rep = static_cast<CCRCDCIrdaConnectReply*>(response);
			if (responseSize >= sizeof(CCRCDCIrdaConnectReply))
				rep->result = 0;
			s_gate_latch.store(true);
			RetryRouteIfNeeded();
			Internal::meter_on_connect();
			Internal::fm_log("ccr connect");
			return 0;
		}
		case CCR_IRDA_COMMAND_SEND:
		{
			if (requestSize < 3)
				return -1;
			auto* req = static_cast<const CCRCDCIrdaSendRequest*>(request);
			auto* rep = static_cast<CCRCDCIrdaSendReply*>(response);
			uint16_t sz = req->size;
			if (sz > 0 && sz <= Internal::METER_MAX_PACKET && (3u + sz) <= requestSize)
			{
				Internal::meter_on_host_packet(req->data, sz);
			}
			if (responseSize >= sizeof(CCRCDCIrdaSendReply))
				rep->result = 0;
			return 0;
		}
		case CCR_IRDA_COMMAND_RECEIVE:
		{
			if (responseSize < 3)
				return -1;
			auto* rep = static_cast<CCRCDCIrdaReceiveReply*>(response);
			uint8_t pkt[Internal::METER_MAX_PACKET]{};
			uint16_t n = Internal::meter_pop_reply(pkt, sizeof(pkt));
			if (!n || static_cast<uint32_t>(n) + 3 > responseSize)
			{
				rep->result = 1;
				rep->size = 0;
				return 0;
			}
			rep->result = 0;
			rep->size = static_cast<uint16_t>(n - 1); // size excludes trailing CRC
			std::memcpy(rep->data, pkt, n);
			return 0;
		}
		case CCR_IRDA_COMMAND_DISCONNECT:
		{
			auto* rep = static_cast<CCRCDCIrdaDisconnectReply*>(response);
			if (responseSize >= sizeof(CCRCDCIrdaDisconnectReply))
				rep->result = 0;
			Internal::meter_on_disconnect();
			s_gate_latch.store(false);
			Internal::fm_log("ccr disconnect");
			return 0;
		}
		default:
			return -1;
		}
	}

	uint32 GetIrcStatus()
	{
		if (!s_gate_latch.load())
			return 0;
		uint32 st = 0;
		if (Internal::meter_is_connected())
			st |= 2; // CONNECTED
		if (Internal::meter_has_data())
			st |= 1; // HAS_DATA
		return st;
	}

	void ClearIrcEvent()
	{
		// Events live in the virtual meter queue; no hardware state to clear
	}

	void IdleTick()
	{
		if (IsEnabled())
			Internal::meter_idle_tick();
	}
}
