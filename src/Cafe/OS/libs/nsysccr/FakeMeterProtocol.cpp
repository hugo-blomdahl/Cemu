/*
 * FakeMeter — FIT METER protocol state machine (virtual IR pedometer).
 *
 * Ported for Cemu HLE from https://github.com/Neverends4/FakeMeter (plugin/src/meter.c)
 * Copyright (c) Wii Fit U Localization Project / Neverends4 — MIT License.
 */

#include "Cafe/OS/libs/nsysccr/FakeMeterInternal.h"

#include "Cafe/CafeSystem.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace FakeMeter::Internal
{
	namespace
	{
		constexpr uint8_t MAGIC = 0xA5;
		constexpr uint8_t IRCU_WAIT_ACK = 0xF0;
		constexpr uint8_t IRCU_WAIT_ACK_FIN = 0xF1;
		constexpr uint8_t IRCU_ACK = 0xF2;
		constexpr uint8_t IRCU_ACK_FINAL = 0xF3;
		constexpr uint8_t IRCU_SEND = 0xF4;
		constexpr uint8_t IRCU_RETRANSMIT = 0xF5;

		constexpr uint8_t CMD_IDENT = 0x00;
		constexpr uint8_t CMD_TIME = 0x01;
		constexpr uint8_t CMD_METS = 0x02;
		constexpr uint8_t CMD_ALT = 0x03;
		constexpr uint8_t CMD_TAG = 0x04;
		constexpr uint8_t CMD_KCAL = 0x05;
		constexpr uint8_t CMD_STEPS = 0x06;

		constexpr uint8_t CMD_SET_IDENT = 0x80;
		constexpr uint8_t CMD_SET_TIME = 0x81;
		constexpr uint8_t CMD_SET_LOCALIZE = 0x82;
		constexpr uint8_t CMD_SET_MII = 0x83;
		constexpr uint8_t CMD_SET_MIIINFO = 0x84;
		constexpr uint8_t CMD_SET_PERSONAL = 0x85;
		constexpr uint8_t CMD_UNPAIR = 0xF0;

		constexpr uint16_t MAX_CHUNK = 0x1FD;
		constexpr uint16_t MAX_READ = 10080;
		constexpr uint32_t MAX_FILE = 300000;
		constexpr uint16_t LOG_1DAY = 120;
		constexpr int MIN_DAYS = 7;
		constexpr int MIN_SLOTS = MIN_DAYS * 1440;

		constexpr uint8_t SCRAMBLE = 0xAA;

		constexpr uint32_t IR_STREAM_TARGET_MS = 1500;
		constexpr uint32_t IR_CHUNK_DELAY_MIN_MS = 35;
		constexpr uint32_t IR_CHUNK_DELAY_MAX_MS = 300;
		constexpr uint32_t SYNC_PRE_DELAY_MS = 1500;

		constexpr uint32_t POLL_FAST_MS = 1000;
		constexpr int POLL_FAST_MAX = 10;
		constexpr uint32_t POLL_SLOW_MS = 5000;
		constexpr uint32_t POLL_RESET_GAP_MS = 10000;
		constexpr uint32_t IDLE_CLEAR_MS = 8000;

		constexpr uint32_t ALT_RUN_MAX = 249;

		// ---- coreinit bridges ----
		struct CalendarTime
		{
			int tm_sec;
			int tm_min;
			int tm_hour;
			int tm_mday;
			int tm_mon;
			int tm_year;
		};

		uint64_t GetOsTimeTicks()
		{
			return coreinit::OSGetTime();
		}

		uint64_t TicksToSeconds(uint64_t ticks)
		{
			return ticks / static_cast<uint64_t>(coreinit::EspressoTime::GetTimerClock());
		}

		uint64_t TicksToMilliseconds(uint64_t ticks)
		{
			const uint64_t clk = static_cast<uint64_t>(coreinit::EspressoTime::GetTimerClock());
			return (ticks / clk) * 1000ULL + ((ticks % clk) * 1000ULL) / clk;
		}

		void SleepMs(uint32_t ms)
		{
			if (ms == 0)
				return;
			coreinit::OSSleepTicks(static_cast<uint64_t>(coreinit::EspressoTime::ConvertMsToTimerTicks(ms)));
		}

		void GetCalendarTime(CalendarTime& out)
		{
			coreinit::OSCalendarTime_t ct{};
			coreinit::OSTicksToCalendarTime(GetOsTimeTicks(), &ct);
			out.tm_sec = ct.second;
			out.tm_min = ct.minute;
			out.tm_hour = ct.hour;
			out.tm_mday = ct.dayOfMonth;
			out.tm_mon = ct.month;
			out.tm_year = ct.year;
		}

		uint64_t GetCurrentTitleId()
		{
			return CafeSystem::GetForegroundTitleId();
		}

		// ---- current profile ----
		char s_dir[96]{};
		uint32_t s_account_id = 0;
		uint32_t s_save_data_id = 0;
		bool s_samu_registered = false;
		bool s_stale_pair = false;
		bool s_route_ok = false;
		bool s_unpaired_cleared = false;

		void profile_path(char* out, uint32_t cap, const char* name)
		{
			std::snprintf(out, cap, "%s/%s", s_dir, name);
		}

		void profile_dir(char* out, uint32_t cap, const char* sub)
		{
			std::snprintf(out, cap, "%s/%s", s_dir, sub);
		}

		void write_pairstate(uint8_t st)
		{
			char path[128];
			if (!s_account_id)
				return;
			std::snprintf(path, sizeof(path), "%s/users/u%08X/pairstate.bin", FM_DIR, s_account_id);
			fm_io_write(path, &st, 1, false);
		}

		// ---- data ----
		std::atomic<bool> s_connected{false};
		bool s_has_ids = false;
		uint8_t s_user[4]{};
		uint8_t s_samu[4]{};
		uint8_t s_flag = 0xFF;

		bool s_silence_rest = false;
		bool s_probe_unowned = false;
		int s_ident_rejects = 0;
		bool s_force_intercept = false;
		bool s_saw_ident = false;
		bool s_saw_other = false;
		bool s_saw_write = false;

		// day values, newest first, at most 60 days
		int s_days = 0;
		uint16_t s_steps[60]{};
		uint16_t s_kcals[60]{};
		uint16_t s_year[60]{};
		uint8_t s_month[60]{};
		uint8_t s_day[60]{};

		// last 7 days of minutes
		int64_t s_today_base = 0;
		int64_t s_min_base = 0;
		int s_tz = 480;
		int s_console_tz = 480;
		int64_t s_export_min = 0;
		bool s_tz_known = false;
		uint32_t s_tz_rev = 0;
		uint8_t s_mets[MIN_SLOTS]{};
		uint8_t s_tag[MIN_SLOTS]{};
		int16_t s_dz[MIN_SLOTS]{};
		bool s_has_min[MIN_SLOTS]{};

		// Sync baseline
		uint32_t s_rev = 0;
		int64_t s_max_abs_min = 0;
		int64_t s_base_last_abs_min = 0;
		int s_base_days = 0;
		uint16_t s_base_year[60]{};
		uint8_t s_base_month[60]{};
		uint8_t s_base_day[60]{};
		uint16_t s_base_steps[60]{};
		uint16_t s_base_kcals[60]{};

		// Pairing watermark
		bool s_pair_known = false;
		int64_t s_pair_at = 0;
		int s_pair_y = 0, s_pair_m = 0, s_pair_d = 0;
		uint16_t s_pair_steps = 0, s_pair_kcal = 0;

		bool s_seen_steps06 = false;
		bool s_has_new_data = false;

		std::atomic<bool> s_answer_session{false};
		int s_poll_count = 0;
		uint64_t s_last_poll_ms = 0;
		std::atomic<uint64_t> s_prev_connect_ms{0};
		std::atomic<bool> s_overlay_live{false};

		// read-command workspace
		uint8_t s_read_buf[MAX_READ]{};
		uint16_t s_read_len = 0;
		uint16_t s_read_off = 0;
		bool s_reading = false;
		bool s_read_final = false;
		uint8_t s_read_cmd = 0;

		// write-command workspace
		uint8_t s_write_cmd = 0;
		uint16_t s_write_arg = 0;
		uint8_t s_write_buf[4096]{};
		uint16_t s_write_len = 0;

		uint8_t s_last_reply[METER_MAX_PACKET]{};
		uint16_t s_last_reply_len = 0;

		constexpr uint8_t Q_SLOTS = 8;
		uint8_t s_q[Q_SLOTS][METER_MAX_PACKET]{};
		uint16_t s_q_len[Q_SLOTS]{};
		uint8_t s_q_head = 0, s_q_tail = 0;
		std::atomic<uint8_t> s_q_count{0};
		uint8_t s_session = 0xF2;

		// ---- helpers ----
		uint8_t crc8(const uint8_t* p, uint32_t n)
		{
			uint8_t c = 0;
			while (n--)
			{
				c ^= *p++;
				for (int i = 0; i < 8; i++)
					c = (c & 0x80) ? static_cast<uint8_t>((c << 1) ^ 0x07) : static_cast<uint8_t>(c << 1);
			}
			return c;
		}

		uint16_t packet_size_for(uint16_t payload_len)
		{
			return static_cast<uint16_t>(payload_len + (payload_len <= 0x3D ? 5 : 6) + 1);
		}

		uint16_t build_packet(uint8_t session, const uint8_t* payload, uint16_t plen,
		                      uint8_t* out, uint16_t expect_payload)
		{
			uint16_t ds = static_cast<uint16_t>(plen + 2);
			uint16_t recv = expect_payload ? packet_size_for(expect_payload) : 0;
			uint16_t n = 0;

			out[n++] = MAGIC;
			out[n++] = session;
			if (plen <= 0x3D)
			{
				out[n++] = static_cast<uint8_t>(ds & 0x3F);
			}
			else
			{
				out[n++] = static_cast<uint8_t>(0x40 | ((ds >> 8) & 0x3F));
				out[n++] = static_cast<uint8_t>(ds & 0xFF);
			}
			out[n++] = static_cast<uint8_t>(recv >> 8);
			out[n++] = static_cast<uint8_t>(recv & 0xFF);
			std::memcpy(out + n, payload, plen);
			n = static_cast<uint16_t>(n + plen);
			out[n] = crc8(out, n);
			n++;
			return n;
		}

		uint16_t parse_packet(const uint8_t* p, uint16_t len, const uint8_t** payload)
		{
			if (len < 6 || p[0] != MAGIC)
				return 0;
			bool large = (p[2] & 0x40) != 0;
			uint16_t hdr = large ? 6 : 5;
			uint16_t ds = large ? static_cast<uint16_t>(((p[2] & 0x3F) << 8) | p[3]) : static_cast<uint16_t>(p[2] & 0x3F);
			if (ds < 2)
				return 0;
			uint16_t plen = static_cast<uint16_t>(ds - 2);
			if (static_cast<uint32_t>(hdr) + plen + 1 > len)
				return 0;
			*payload = p + hdr;
			return plen;
		}

		void queue_push(const uint8_t* pkt, uint16_t len)
		{
			uint8_t cnt = s_q_count.load();
			if (cnt >= Q_SLOTS)
			{
				s_q_head = static_cast<uint8_t>((s_q_head + 1) % Q_SLOTS);
				cnt--;
			}
			std::memcpy(s_q[s_q_tail], pkt, len);
			s_q_len[s_q_tail] = len;
			s_q_tail = static_cast<uint8_t>((s_q_tail + 1) % Q_SLOTS);
			s_q_count.store(static_cast<uint8_t>(cnt + 1));
		}

		void queue_ircu(const uint8_t* ircu, uint16_t len, uint16_t expect_payload)
		{
			uint8_t pkt[METER_MAX_PACKET];
			uint16_t n = build_packet(s_session, ircu, len, pkt, expect_payload);
			queue_push(pkt, n);
			std::memcpy(s_last_reply, pkt, n);
			s_last_reply_len = n;
		}

		void queue_ack(bool final, uint16_t expect_payload)
		{
			uint8_t b = final ? IRCU_ACK_FINAL : IRCU_ACK;
			queue_ircu(&b, 1, expect_payload);
		}

		int64_t days_from_civil(int y, int m, int d)
		{
			y -= m <= 2;
			int era = (y >= 0 ? y : y - 399) / 400;
			unsigned yoe = static_cast<unsigned>(y - era * 400);
			unsigned doy = static_cast<unsigned>((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
			unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
			return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
		}

		int64_t now_epoch_minute()
		{
			const uint64_t k2000 = 946684800ULL;
			uint64_t secs = TicksToSeconds(GetOsTimeTicks());
			return static_cast<int64_t>((k2000 + secs) / 60);
		}

		int64_t true_epoch_minute()
		{
			return now_epoch_minute() - s_console_tz;
		}

		int32_t to_dec(const uint8_t* b, int bytes)
		{
			int32_t v = 0;
			for (int i = 0; i < bytes; i++)
				v = (v << 8) | b[i];
			return v;
		}

		uint32_t be32(const uint8_t* p)
		{
			return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
			       (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
		}

		void clear_owner()
		{
			char path[128];
			const char empty[] = "{}";
			profile_path(path, sizeof(path), "owner.json");
			fm_io_write(path, empty, 2, false);
		}

		void write_profile_json()
		{
			char path[128];
			char buf[256];
			uint32_t uid = s_has_ids ? be32(s_user) : s_save_data_id;
			uint32_t sid = s_has_ids ? be32(s_samu) : 0;
			profile_path(path, sizeof(path), "profile.json");
			std::snprintf(buf, sizeof(buf),
			              "{\"account_id\":\"%08X\",\"save_data_id\":%u,\"save_data_id_hex\":\"%08X\","
			              "\"samu_id\":%u,\"samu_id_hex\":\"%08X\"}\n",
			              s_account_id, uid, uid, sid, sid);
			fm_io_write(path, buf, static_cast<uint32_t>(std::strlen(buf)), false);
		}

		void load_ids();
		int key_int(const char* text, const char* key, int def);

		uint32_t purge_user_dir(uint32_t account)
		{
			static const char* const files[] = {
				"sync_state.txt", "meter_data.txt", "personal.bin",
				"ids.bin", "owner.json", "pair.txt",
				"mii/bank0.bin", "mii/bank1.bin", "mii/bank2.bin", "mii/bank3.bin",
				"mii/bank4.bin", "mii/bank5.bin", "mii/bank6.bin", "mii/bank7.bin",
			};
			char dir[96], path[160];
			uint32_t n = 0;
			std::snprintf(dir, sizeof(dir), "%s/users/u%08X", FM_DIR, account);
			for (const char* f : files)
			{
				std::snprintf(path, sizeof(path), "%s/%s", dir, f);
				if (fm_io_remove(path))
					n++;
			}
			uint8_t ff[9];
			std::memset(ff, 0xFF, sizeof(ff));
			std::snprintf(path, sizeof(path), "%s/ids.bin", dir);
			fm_io_write(path, ff, 9, false);
			return n;
		}

		void purge_user_data()
		{
			uint32_t n = purge_user_dir(s_account_id);
			s_days = 0;
			s_base_days = 0;
			s_base_last_abs_min = 0;
			s_pair_known = false;
			s_pair_at = 0;
			s_max_abs_min = 0;
			s_has_new_data = false;
			s_answer_session.store(false);
			s_seen_steps06 = false;
			std::memset(s_has_min, 0, sizeof(s_has_min));
			fm_log_u("unpair: purged files=", n);
		}

		void sweep_stale_accounts()
		{
			uint32_t stale[16];
			int n = fm_route_stale_accounts(stale, 16);
			for (int i = 0; i < n; i++)
			{
				if (stale[i] == s_account_id)
					continue;
				uint32_t k = purge_user_dir(stale[i]);
				char line[80];
				std::snprintf(line, sizeof(line), "sweep: u%08X unregistered, purged=", stale[i]);
				fm_log_u(line, k);
			}
		}

		void clear_unpaired_state()
		{
			char path[128];
			uint8_t ff[9];

			purge_user_data();

			std::memset(ff, 0xFF, sizeof(ff));
			profile_path(path, sizeof(path), "ids.bin");
			fm_io_write(path, ff, 9, false);
			s_has_ids = false;
			std::memset(s_user, 0, 4);
			std::memset(s_samu, 0, 4);
			s_flag = 0xFF;
			clear_owner();
			write_profile_json();
			write_pairstate(0);
			fm_log("route: registration flag=0, user data purged");
		}

		void meter_refresh_route()
		{
			if (!s_route_ok)
				return;

			fm_route_info ri{};
			if (!fm_route_probe(&ri))
				return;
			if (ri.account_id != s_account_id)
				return;

			s_samu_registered = ri.samu_registered;
			s_save_data_id = ri.save_data_id;
			s_stale_pair = ri.stale_pair;

			if (s_stale_pair)
			{
				if (!s_unpaired_cleared)
				{
					clear_unpaired_state();
					s_unpaired_cleared = true;
				}
				s_has_ids = false;
				return;
			}

			s_unpaired_cleared = false;
			load_ids();
			if (s_has_ids && be32(s_user) != s_save_data_id)
			{
				s_has_ids = false;
				fm_log("route: saveDataID mismatch, treat unpaired");
			}
		}

		void pair_snapshot()
		{
			CalendarTime ct{};
			GetCalendarTime(ct);
			uint16_t y = static_cast<uint16_t>(ct.tm_year);
			uint8_t m = static_cast<uint8_t>(ct.tm_mon + 1);
			uint8_t d = static_cast<uint8_t>(ct.tm_mday);
			s_pair_known = true;
			s_pair_at = true_epoch_minute();
			s_pair_y = y;
			s_pair_m = m;
			s_pair_d = d;
			s_pair_steps = 0;
			s_pair_kcal = 0;
			for (int i = 0; i < s_days; i++)
			{
				if (s_year[i] == y && s_month[i] == m && s_day[i] == d)
				{
					s_pair_steps = s_steps[i];
					s_pair_kcal = s_kcals[i];
					break;
				}
			}
			fm_log_u("pair: snapshot at=", static_cast<uint32_t>(s_pair_at));
			fm_log_u("pair: day steps=", static_cast<uint32_t>(s_pair_steps));
			fm_log_u("pair: day kcal=", static_cast<uint32_t>(s_pair_kcal));
		}

		void pair_save()
		{
			char buf[96];
			char path[128];
			int n = std::snprintf(buf, sizeof(buf), "at=%lld\n%04d-%02d-%02d %u %u\n",
			                      static_cast<long long>(s_pair_at), s_pair_y, s_pair_m, s_pair_d,
			                      static_cast<unsigned>(s_pair_steps), static_cast<unsigned>(s_pair_kcal));
			profile_path(path, sizeof(path), "pair.txt");
			if (fm_io_write(path, buf, static_cast<uint32_t>(n), false))
				fm_log("pair: saved");
			else
				fm_log("pair: save FAILED");
		}

		int pair_cmp_day(int y, int m, int d)
		{
			if (y != s_pair_y) return y < s_pair_y ? -1 : 1;
			if (m != s_pair_m) return m < s_pair_m ? -1 : 1;
			if (d != s_pair_d) return d < s_pair_d ? -1 : 1;
			return 0;
		}

		void load_ids()
		{
			uint8_t b[9];
			uint32_t n = 0;
			char path[128];
			s_has_ids = false;
			profile_path(path, sizeof(path), "ids.bin");
			if (!fm_io_read(path, b, sizeof(b), &n) || n != 9)
				return;
			bool all_ff = true;
			for (int i = 0; i < 9; i++)
			{
				if (b[i] != 0xFF)
				{
					all_ff = false;
					break;
				}
			}
			if (all_ff)
				return;
			std::memcpy(s_user, b, 4);
			std::memcpy(s_samu, b + 4, 4);
			s_flag = (b[8] == 0xFF) ? 0x00 : b[8];
			s_has_ids = true;
		}

		void save_ids()
		{
			uint8_t b[9];
			char path[128];
			uint32_t uid = be32(s_user);
			uint32_t sid = be32(s_samu);

			std::memcpy(b, s_user, 4);
			std::memcpy(b + 4, s_samu, 4);
			b[8] = s_flag;
			profile_path(path, sizeof(path), "ids.bin");
			fm_io_write(path, b, 9, false);

			s_save_data_id = uid;
			s_samu_registered = true;
			s_unpaired_cleared = false;
			write_profile_json();
			clear_owner();

			s_base_days = 0;
			s_base_last_abs_min = 0;
			profile_path(path, sizeof(path), "sync_state.txt");
			fm_io_write(path, "rev=0\nlast_abs_min=0\n", 20, false);
			fm_log("pairing: sync baseline reset");

			pair_snapshot();
			pair_save();

			write_pairstate(2);

			fm_log_u("saved ids user=", uid);
			fm_log_u("saved ids samu=", sid);
		}

		bool tz_load()
		{
			char path[128], buf[96];
			uint32_t len = 0;
			std::snprintf(path, sizeof(path), "%s/console_tz.txt", FM_DIR);
			if (!fm_io_read(path, buf, sizeof(buf) - 1, &len))
				return false;
			buf[len] = 0;
			int tz = key_int(buf, "tz=", 0);
			if (tz < -720 || tz > 840)
				return false;
			s_console_tz = tz;
			s_tz_rev = static_cast<uint32_t>(key_int(buf, "rev=", 0));
			s_tz_known = true;
			return true;
		}

		void tz_save()
		{
			char path[128], buf[96];
			int n = std::snprintf(buf, sizeof(buf), "tz=%d\nrev=%u\n", s_console_tz, static_cast<unsigned>(s_tz_rev));
			std::snprintf(path, sizeof(path), "%s/console_tz.txt", FM_DIR);
			fm_io_write(path, buf, static_cast<uint32_t>(n), false);
		}

		int key_int_sub(const char* text, const char* key, int def)
		{
			const char* p = std::strstr(text, key);
			if (!p)
				return def;
			p += std::strlen(key);
			int v = 0;
			bool neg = false;
			if (*p == '-')
			{
				neg = true;
				p++;
			}
			while (*p >= '0' && *p <= '9')
				v = v * 10 + (*p++ - '0');
			return neg ? -v : v;
		}

		int key_int(const char* text, const char* key, int def)
		{
			const char* p = text;
			uint32_t kl = static_cast<uint32_t>(std::strlen(key));
			while (p && *p)
			{
				if (std::strncmp(p, key, kl) == 0)
				{
					p += kl;
					int v = 0;
					bool neg = false;
					if (*p == '-')
					{
						neg = true;
						p++;
					}
					while (*p >= '0' && *p <= '9')
						v = v * 10 + (*p++ - '0');
					return neg ? -v : v;
				}
				p = std::strchr(p, '\n');
				if (p)
					p++;
			}
			return def;
		}

		void pair_load()
		{
			char text[256];
			uint32_t len = 0;
			char path[128];
			int y = 0, m = 0, d = 0, st = 0, kc = 0;

			s_pair_known = false;
			s_pair_at = 0;
			profile_path(path, sizeof(path), "pair.txt");
			if (!fm_io_read(path, text, sizeof(text) - 1, &len))
				return;
			text[len] = 0;
			s_pair_at = static_cast<int64_t>(key_int(text, "at=", 0));
			const char* nl = std::strchr(text, '\n');
			if (!nl)
				return;
			if (std::sscanf(nl + 1, "%d-%d-%d %d %d", &y, &m, &d, &st, &kc) != 5)
				return;
			if (y < 2000 || m < 1 || m > 12 || d < 1 || d > 31)
				return;
			s_pair_y = y;
			s_pair_m = m;
			s_pair_d = d;
			s_pair_steps = static_cast<uint16_t>(st < 0 ? 0 : (st > 0xFFFF ? 0xFFFF : st));
			s_pair_kcal = static_cast<uint16_t>(kc < 0 ? 0 : (kc > 0xFFFF ? 0xFFFF : kc));
			s_pair_known = true;
			fm_log("pair: loaded");
		}

		bool same_date(int i, int y, int m, int d)
		{
			return s_base_year[i] == static_cast<uint16_t>(y) &&
			       s_base_month[i] == static_cast<uint8_t>(m) &&
			       s_base_day[i] == static_cast<uint8_t>(d);
		}

		int find_base(int y, int m, int d)
		{
			for (int i = 0; i < s_base_days; i++)
			{
				if (same_date(i, y, m, d))
					return i;
			}
			return -1;
		}

		void load_sync_state()
		{
			std::vector<char> text(8192);
			uint32_t len = 0;
			char path[128];

			s_base_days = 0;
			s_base_last_abs_min = 0;
			profile_path(path, sizeof(path), "sync_state.txt");
			if (!fm_io_read(path, text.data(), static_cast<uint32_t>(text.size() - 1), &len))
			{
				fm_log("sync_state.txt not found (first sync)");
				return;
			}
			text[len] = 0;
			s_base_last_abs_min = static_cast<int64_t>(key_int(text.data(), "last_abs_min=", 0));

			const char* p = text.data();
			while (*p && s_base_days < 60)
			{
				const char* e = std::strchr(p, '\n');
				if (!e)
					e = p + std::strlen(p);
				if (p[0] == 'd' && p[1] == ' ')
				{
					const char* q = p + 2;
					int y = 0, m = 0, d = 0, steps = 0, kcal = 0;
					while (*q >= '0' && *q <= '9') y = y * 10 + (*q++ - '0');
					if (*q == '-') q++;
					while (*q >= '0' && *q <= '9') m = m * 10 + (*q++ - '0');
					if (*q == '-') q++;
					while (*q >= '0' && *q <= '9') d = d * 10 + (*q++ - '0');
					while (*q == ' ') q++;
					while (*q >= '0' && *q <= '9') steps = steps * 10 + (*q++ - '0');
					while (*q == ' ') q++;
					while (*q >= '0' && *q <= '9') kcal = kcal * 10 + (*q++ - '0');
					s_base_year[s_base_days] = static_cast<uint16_t>(y);
					s_base_month[s_base_days] = static_cast<uint8_t>(m);
					s_base_day[s_base_days] = static_cast<uint8_t>(d);
					s_base_steps[s_base_days] = static_cast<uint16_t>(steps > 0xFFFF ? 0xFFFF : steps);
					s_base_kcals[s_base_days] = static_cast<uint16_t>(kcal > 0xFFFF ? 0xFFFF : kcal);
					s_base_days++;
				}
				p = (*e ? e + 1 : e);
			}
			fm_log_u("sync_state days=", static_cast<uint32_t>(s_base_days));
			fm_log_u("sync_state last_min=", static_cast<uint32_t>(s_base_last_abs_min));
		}

		void save_sync_state()
		{
			char buf[4096];
			uint32_t n = 0;
			char path[128];

			int64_t now = true_epoch_minute();
			if (s_max_abs_min > now)
				s_max_abs_min = now;
			n += static_cast<uint32_t>(std::snprintf(buf + n, sizeof(buf) - n,
			                                         "rev=%u\nlast_abs_min=%lld\n",
			                                         s_rev, static_cast<long long>(s_max_abs_min)));
			CalendarTime ct{};
			GetCalendarTime(ct);
			n += static_cast<uint32_t>(std::snprintf(buf + n, sizeof(buf) - n,
			                                         "state=complete\nsynced_at=%04d-%02d-%02d %02d:%02d\n",
			                                         ct.tm_year, ct.tm_mon + 1, ct.tm_mday, ct.tm_hour, ct.tm_min));
			for (int i = 0; i < s_days && n + 96 < sizeof(buf); i++)
			{
				n += static_cast<uint32_t>(std::snprintf(buf + n, sizeof(buf) - n,
				                                         "d %04u-%02u-%02u %u %u\n",
				                                         s_year[i], s_month[i], s_day[i],
				                                         s_steps[i], s_kcals[i]));
			}
			profile_path(path, sizeof(path), "sync_state.txt");
			if (fm_io_write(path, buf, n, false))
			{
				fm_log_u("sync_state saved rev=", s_rev);
				s_base_days = s_days;
				for (int i = 0; i < s_days && i < 60; i++)
				{
					s_base_year[i] = s_year[i];
					s_base_month[i] = s_month[i];
					s_base_day[i] = s_day[i];
					s_base_steps[i] = s_steps[i];
					s_base_kcals[i] = s_kcals[i];
				}
				s_base_last_abs_min = s_max_abs_min;
				s_has_new_data = false;
			}
			else
			{
				fm_log("sync_state write FAILED");
			}
		}

		bool compute_has_new_data()
		{
			for (int i = 0; i < s_days; i++)
			{
				int b = find_base(s_year[i], s_month[i], s_day[i]);
				uint16_t bs = (b >= 0) ? s_base_steps[b] : 0;
				uint16_t bk = (b >= 0) ? s_base_kcals[b] : 0;
				if (s_steps[i] > bs || s_kcals[i] > bk)
					return true;
			}
			for (int idx = 0; idx < MIN_SLOTS; idx++)
			{
				if (!s_has_min[idx])
					continue;
				int64_t abs_min = s_min_base + idx;
				if (abs_min > s_base_last_abs_min)
					return true;
			}
			return false;
		}

		void parse_meter_data()
		{
			std::vector<char> text(MAX_FILE + 1);
			uint32_t len = 0;
			bool complete = false;
			int first_nf = -1;

			s_days = 0;
			s_rev = 0;
			s_max_abs_min = s_base_last_abs_min;
			s_has_new_data = false;
			std::memset(s_has_min, 0, sizeof(s_has_min));

			pair_load();

			char path[128];
			profile_path(path, sizeof(path), "meter_data.txt");
			if (!fm_io_read(path, text.data(), MAX_FILE, &len))
			{
				fm_log("meter_data.txt not found");
				return;
			}
			text[len] = 0;
			s_rev = static_cast<uint32_t>(key_int_sub(text.data(), "rev=", 0));
			fm_log_u("meter_data bytes=", len);
			fm_log_u("meter_data rev=", s_rev);

			int tz = key_int(text.data(), "# tz_offset_min=", 480);
			if (tz < -720 || tz > 840)
				tz = 480;
			s_tz = tz;

			CalendarTime ct{};
			GetCalendarTime(ct);
			int64_t today_days = days_from_civil(ct.tm_year, ct.tm_mon + 1, ct.tm_mday);

			int64_t tick_min = now_epoch_minute();
			s_export_min = key_int(text.data(), "# export_epoch_min=", 0);
			if (s_export_min <= 0)
			{
				if (!s_tz_known)
					s_console_tz = s_tz;
			}
			else if (s_rev != s_tz_rev)
			{
				int64_t diff = tick_min - s_export_min;
				int est = static_cast<int>((diff >= 0 ? diff + 7 : diff - 7) / 15) * 15;
				int d_phone = est - s_tz;
				if (d_phone < 0)
					d_phone = -d_phone;
				if (est < -720 || est > 840)
				{
					if (!s_tz_known)
						s_console_tz = s_tz;
				}
				else if (d_phone > 120)
				{
					if (!s_tz_known)
						s_console_tz = s_tz;
				}
				else if (!s_tz_known)
				{
					s_console_tz = est;
				}
				else
				{
					int d = est - s_console_tz;
					if (d < 0)
						d = -d;
					if (d >= 30)
						s_console_tz = est;
				}
				s_tz_rev = s_rev;
				s_tz_known = true;
				tz_save();
			}
			else if (!s_tz_known)
			{
				s_console_tz = s_tz;
			}

			s_today_base = today_days * 1440 - s_console_tz;
			s_min_base = s_today_base - (MIN_DAYS - 1) * 1440;

			const char* p = text.data();
			while (*p)
			{
				const char* e = std::strchr(p, '\n');
				if (!e)
					e = p + std::strlen(p);

				if (p[0] == '#' && p[1] == ' ' && p[2] == 'e' && std::strncmp(p, "# end=1", 7) == 0)
				{
					complete = true;
				}
				else if (p[0] == 'D' && p[1] == ' ')
				{
					if (s_days < 60)
					{
						const char* q = p + 2;
						int y = 0, m = 0, d = 0;
						while (*q >= '0' && *q <= '9' && q < p + 12) y = y * 10 + (*q++ - '0');
						if (*q == '-') q++;
						while (*q >= '0' && *q <= '9') m = m * 10 + (*q++ - '0');
						if (*q == '-') q++;
						while (*q >= '0' && *q <= '9') d = d * 10 + (*q++ - '0');
						int steps = 0, kcal = 0;
						while (*q == ' ') q++;
						while (*q >= '0' && *q <= '9') steps = steps * 10 + (*q++ - '0');
						while (*q == ' ') q++;
						while (*q >= '0' && *q <= '9') kcal = kcal * 10 + (*q++ - '0');
						s_year[s_days] = static_cast<uint16_t>(y);
						s_month[s_days] = static_cast<uint8_t>(m);
						s_day[s_days] = static_cast<uint8_t>(d);
						s_steps[s_days] = static_cast<uint16_t>(steps > 0xFFFF ? 0xFFFF : steps);
						s_kcals[s_days] = static_cast<uint16_t>(kcal > 0xFFFF ? 0xFFFF : kcal);
						s_days++;
					}
				}
				else if (p[0] == 'M' && p[1] == ' ')
				{
					const char* q = p + 2;
					int64_t absMin = 0;
					while (*q >= '0' && *q <= '9') absMin = absMin * 10 + (*q++ - '0');
					int f[8] = {0};
					int nf = 0;
					for (;;)
					{
						while (*q == ' ') q++;
						if (!(*q == '-' || (*q >= '0' && *q <= '9')))
							break;
						bool neg = false;
						if (*q == '-')
						{
							neg = true;
							q++;
						}
						int v = 0;
						while (*q >= '0' && *q <= '9') v = v * 10 + (*q++ - '0');
						if (nf < 8)
							f[nf++] = neg ? -v : v;
					}
					if (first_nf < 0)
						first_nf = nf;
					if (nf >= 3)
					{
						int b = (nf >= 4) ? 1 : 0;
						int idx = static_cast<int>(absMin - s_min_base);
						if (idx >= 0 && idx < MIN_SLOTS)
						{
							if (absMin > s_max_abs_min)
								s_max_abs_min = absMin;
							int mets = f[b];
							if (mets < 0) mets = 0;
							if (mets > 253) mets = 253;
							s_mets[idx] = static_cast<uint8_t>(mets);
							s_tag[idx] = static_cast<uint8_t>(f[b + 1] & 0xFF);
							int dz = f[b + 2];
							if (dz > 127) dz = 127;
							if (dz < -120) dz = -120;
							s_dz[idx] = static_cast<int16_t>(dz);
							s_has_min[idx] = true;
						}
					}
				}
				p = (*e ? e + 1 : e);
			}
			fm_log_u("parsed days=", static_cast<uint32_t>(s_days));
			if (!complete)
				fm_log("meter_data incomplete (no # end=1)");
			s_has_new_data = complete && compute_has_new_data();
			fm_log_u("has_new=", s_has_new_data ? 1u : 0u);
		}

		void build_time(uint8_t* out)
		{
			CalendarTime ct{};
			GetCalendarTime(ct);
			out[0] = 0;
			out[1] = static_cast<uint8_t>(ct.tm_year % 100);
			out[2] = static_cast<uint8_t>(ct.tm_mon + 1);
			out[3] = static_cast<uint8_t>(ct.tm_mday);
			out[4] = static_cast<uint8_t>(ct.tm_hour);
			out[5] = static_cast<uint8_t>(ct.tm_min);
		}

		uint16_t day_value(int i, bool kcal)
		{
			int b = find_base(s_year[i], s_month[i], s_day[i]);
			uint16_t cur = kcal ? s_kcals[i] : s_steps[i];
			uint16_t old = (b >= 0) ? (kcal ? s_base_kcals[b] : s_base_steps[b]) : 0;

			if (s_pair_known)
			{
				int c = pair_cmp_day(s_year[i], s_month[i], s_day[i]);
				if (c < 0)
					return 0xFFFF;
				if (c == 0)
				{
					uint16_t snap = kcal ? s_pair_kcal : s_pair_steps;
					cur = (cur > snap) ? static_cast<uint16_t>(cur - snap) : static_cast<uint16_t>(0);
					old = 0;
				}
			}

			if (cur > 0xFFF9)
				cur = 0xFFF9;
			if (fm_day_abs())
			{
				if (cur == 0 && old == 0)
					return 0xFFFF;
				return cur;
			}
			if (cur <= old)
				return 0xFFFF;
			uint32_t d = static_cast<uint32_t>(cur) - old;
			return static_cast<uint16_t>(d > 0xFFFF ? 0xFFFF : d);
		}

		uint16_t build_u16_stream(uint8_t* out, uint16_t size, bool kcal)
		{
			uint16_t vpos = 0;
			if (size < 26)
				return size;
			std::memset(out, 0xFF, size);

			uint16_t base = static_cast<uint16_t>(size - 24);
			uint16_t limit = base;

			for (int i = 0; i < s_days && vpos + 2 <= limit; i++)
			{
				uint16_t v = day_value(i, kcal);
				out[vpos++] = static_cast<uint8_t>(v >> 8);
				out[vpos++] = static_cast<uint8_t>(v & 0xFF);
			}

			uint16_t y = 2026, m = 1, d = 1;
			if (s_days > 0)
			{
				y = s_year[0];
				m = s_month[0];
				d = s_day[0];
			}
			else
			{
				CalendarTime ct{};
				GetCalendarTime(ct);
				y = static_cast<uint16_t>(ct.tm_year);
				m = static_cast<uint8_t>(ct.tm_mon + 1);
				d = static_cast<uint8_t>(ct.tm_mday);
			}
			uint16_t w[12];
			w[0] = 0; w[1] = 0; w[2] = 0;
			w[3] = d; w[4] = m; w[5] = static_cast<uint16_t>(y % 100);
			w[6] = 0xFFFD;
			w[7] = 0;
			w[8] = static_cast<uint16_t>(s_days);
			w[9] = m; w[10] = static_cast<uint16_t>(y % 100);
			w[11] = 0xFFFE;
			for (int i = 0; i < 12; i++)
			{
				out[base + i * 2] = static_cast<uint8_t>(w[i] >> 8);
				out[base + i * 2 + 1] = static_cast<uint8_t>(w[i] & 0xFF);
			}
			return size;
		}

		uint16_t alt_flush_zeros(uint8_t* out, uint16_t w, uint16_t size, uint32_t* zrun)
		{
			while (*zrun && w + 2 <= size)
			{
				uint32_t n = *zrun > ALT_RUN_MAX ? ALT_RUN_MAX : *zrun;
				out[w++] = static_cast<uint8_t>(n);
				out[w++] = 0;
				*zrun -= n;
			}
			*zrun = 0;
			return w;
		}

		uint16_t build_minute_stream(uint8_t* out, uint16_t size, uint8_t kind)
		{
			int64_t now = true_epoch_minute();
			uint16_t w = 0;
			uint32_t zrun = 0;
			bool rle = (kind == CMD_ALT || kind == CMD_TAG || kind == CMD_METS);

			for (uint16_t i = 0; i < size; i++)
			{
				int64_t abs_min = now - static_cast<int64_t>(i);
				int idx = static_cast<int>(abs_min - s_min_base);
				bool have = (idx >= 0 && idx < MIN_SLOTS && s_has_min[idx]);
				if (have && s_pair_known && abs_min < s_pair_at)
					have = false;

				uint8_t v;
				if (kind == CMD_METS)
				{
					v = have ? s_mets[idx] : 20;
				}
				else if (kind == CMD_TAG)
				{
					v = have ? s_tag[idx] : 2;
					if (v == 0xFC || v == 0xFD || v == 0xFE || v == 0xFF)
						v = 0xF9;
				}
				else
				{
					int dz = have ? s_dz[idx] : 0;
					if (dz > 127) dz = 127;
					if (dz < -120) dz = -120;
					if (dz > 0) v = static_cast<uint8_t>(dz);
					else if (dz < 0) v = static_cast<uint8_t>(0x7F - dz);
					else v = 0;
				}

				if (rle)
				{
					if (v == 0)
					{
						zrun++;
						continue;
					}
					if (zrun)
						w = alt_flush_zeros(out, w, size, &zrun);
				}
				if (w < size)
					out[w++] = v;
			}
			if (rle)
			{
				w = alt_flush_zeros(out, w, size, &zrun);
				while (w < size)
					out[w++] = 0xFF;
			}
			return size;
		}

		void build_read(uint8_t cmd, uint16_t size)
		{
			if (!size)
			{
				if (cmd == CMD_IDENT) size = 9;
				else if (cmd == CMD_TIME) size = 6;
				else if (cmd == CMD_KCAL || cmd == CMD_STEPS) size = LOG_1DAY;
				else size = 1440;
			}
			if (size > MAX_READ)
				size = MAX_READ;

			uint16_t outlen = size;
			switch (cmd)
			{
			case CMD_IDENT:
				if (s_has_ids && !s_probe_unowned)
				{
					std::memcpy(s_read_buf, s_user, 4);
					std::memcpy(s_read_buf + 4, s_samu, 4);
					s_read_buf[8] = s_flag;
				}
				else
				{
					std::memset(s_read_buf, 0xFF, size);
				}
				break;
			case CMD_TIME:
				build_time(s_read_buf);
				break;
			case CMD_METS:
			case CMD_ALT:
			case CMD_TAG:
				outlen = build_minute_stream(s_read_buf, size, cmd);
				break;
			case CMD_KCAL:
				build_u16_stream(s_read_buf, size, true);
				break;
			case CMD_STEPS:
				build_u16_stream(s_read_buf, size, false);
				break;
			default:
				std::memset(s_read_buf, 0xFF, size);
				break;
			}

			for (uint16_t i = 0; i < outlen; i++)
				s_read_buf[i] ^= SCRAMBLE;

			s_read_len = outlen;
			s_read_off = 0;
			s_reading = true;
			s_read_final = false;
			s_read_cmd = cmd;
		}

		void send_next_chunk()
		{
			uint16_t remain = static_cast<uint16_t>(s_read_len - s_read_off);
			if (remain == 0)
			{
				s_read_final = true;
				return;
			}

			uint16_t blocks = static_cast<uint16_t>((s_read_len + MAX_CHUNK - 1) / MAX_CHUNK);
			uint32_t delay = IR_CHUNK_DELAY_MIN_MS;
			if (blocks > 1)
			{
				delay = IR_STREAM_TARGET_MS / blocks;
				if (delay < IR_CHUNK_DELAY_MIN_MS) delay = IR_CHUNK_DELAY_MIN_MS;
				if (delay > IR_CHUNK_DELAY_MAX_MS) delay = IR_CHUNK_DELAY_MAX_MS;
			}
			SleepMs(delay);

			uint16_t n = remain > MAX_CHUNK ? MAX_CHUNK : remain;
			uint8_t buf[MAX_CHUNK + 1];
			bool final = static_cast<uint16_t>(s_read_off + n) >= s_read_len;
			buf[0] = final ? IRCU_WAIT_ACK_FIN : IRCU_WAIT_ACK;
			std::memcpy(buf + 1, s_read_buf + s_read_off, n);
			s_read_off = static_cast<uint16_t>(s_read_off + n);
			s_read_final = final;

			queue_ircu(buf, static_cast<uint16_t>(n + 1), 1);
		}

		void path_bank(char* out, const char* dir, int idx)
		{
			std::snprintf(out, 128, "%s/bank%d.bin", dir, idx);
		}

		bool reroute_account(uint32_t account)
		{
			fm_route_info ri{};
			if (!fm_route_probe_one(account, &ri))
			{
				fm_log("switch: Step0 unreadable, keep current route");
				return false;
			}
			char profile[96];
			std::snprintf(profile, sizeof(profile), "%s/users/u%08X", FM_DIR, account);
			fm_io_mkdir(profile);
			meter_set_profile(profile, &ri);

			s_q_head = s_q_tail = 0;
			s_q_count.store(0);
			s_reading = false;
			s_seen_steps06 = false;
			s_has_new_data = false;
			s_answer_session.store(false);
			s_silence_rest = false;
			meter_init();
			write_pairstate(s_has_ids ? 2 : 0);

			char buf[192];
			if (ri.step0_found)
			{
				std::snprintf(buf, sizeof(buf),
				              "account_id=%08X\n"
				              "save_data_id=%u\n"
				              "save_data_id_hex=%08X\n"
				              "samu_registered=%d\n"
				              "title=%08X\n",
				              ri.account_id, ri.save_data_id, ri.save_data_id,
				              static_cast<int>(ri.samu_registered), ri.title_lo);
			}
			else
			{
				std::snprintf(buf, sizeof(buf),
				              "account_id=%08X\n"
				              "save_data_id=0\n"
				              "save_data_id_hex=00000000\n"
				              "samu_registered=0\n"
				              "title=%08X\n",
				              account, static_cast<uint32_t>(GetCurrentTitleId() & 0xFFFFFFFFu));
			}
			fm_io_write("wiiu/fake_meter/current.txt", buf, static_cast<uint32_t>(std::strlen(buf)), false);

			fm_overlay_text("User switched");
			s_overlay_live.store(true);
			fm_log_u("switch: rerouted to u", account);
			return true;
		}

		void silence_rest_of_session()
		{
			s_answer_session.store(false);
			s_silence_rest = true;
			s_q_head = s_q_tail = 0;
			s_q_count.store(0);
			s_reading = false;
		}

		void apply_write()
		{
			uint8_t* d = s_write_buf;
			for (uint16_t i = 0; i < s_write_len; i++)
				d[i] ^= SCRAMBLE;

			switch (s_write_cmd)
			{
			case CMD_SET_IDENT:
				if (s_write_len >= 9)
				{
					uint32_t uid = be32(d);
					if (s_save_data_id && uid != s_save_data_id)
					{
						uint32_t target = 0;
						bool known = fm_route_find_by_saveid(uid, &target);
						int st = known ? fm_route_pairstate(target) : -1;
						fm_log_u("switch: 0x80 save=", uid);
						if (known && st == 0)
						{
							if (reroute_account(target))
							{
								std::memcpy(s_user, d, 4);
								std::memcpy(s_samu, d + 4, 4);
								s_flag = (d[8] == 0xFF) ? 0x00 : d[8];
								s_has_ids = true;
								save_ids();
								fm_route_idmap_update(target, uid, 2);
								s_probe_unowned = false;
								s_ident_rejects = 0;
								s_force_intercept = false;
								fm_capture_pt_reset_rejects();
							}
							else
							{
								silence_rest_of_session();
							}
						}
						else if (st == 1 || st == 2)
						{
							if (reroute_account(target))
							{
								fm_route_idmap_update(target, uid, st);
								s_probe_unowned = false;
								s_ident_rejects = 0;
								s_force_intercept = false;
								fm_capture_pt_reset_rejects();
							}
							silence_rest_of_session();
						}
						else
						{
							std::memcpy(s_user, d, 4);
							std::memcpy(s_samu, d + 4, 4);
							s_flag = (d[8] == 0xFF) ? 0x00 : d[8];
							s_has_ids = true;
							save_ids();
							fm_route_idmap_update(s_account_id, uid, 2);
						}
					}
					else
					{
						std::memcpy(s_user, d, 4);
						std::memcpy(s_samu, d + 4, 4);
						s_flag = (d[8] == 0xFF) ? 0x00 : d[8];
						s_has_ids = true;
						save_ids();
						fm_route_idmap_update(s_account_id, uid, 2);
					}
				}
				break;
			case CMD_SET_TIME:
				fm_log("skip time.bin");
				break;
			case CMD_SET_PERSONAL:
				if (s_write_len >= 15)
				{
					char path[128];
					int32_t met = static_cast<int32_t>(d[0]);
					int32_t goal = to_dec(d + 2, 2);
					int32_t avg = to_dec(d + 13, 2);
					profile_path(path, sizeof(path), "personal.bin");
					fm_io_write(path, d, 15, false);
					fm_log_u("saved personal met=", static_cast<uint32_t>(met));
					fm_log_u("saved personal goal=", static_cast<uint32_t>(goal));
					fm_log_u("saved personal avg=", static_cast<uint32_t>(avg));
				}
				break;
			case CMD_SET_MII:
				if (s_write_len == 400 && s_write_arg < 8)
				{
					char path[128];
					char dir[128];
					profile_dir(dir, sizeof(dir), "mii");
					fm_io_mkdir(dir);
					path_bank(path, dir, static_cast<int>(s_write_arg));
					fm_io_write(path, d, 400, false);
					fm_log_u("saved bank=", s_write_arg);
				}
				break;
			case CMD_SET_LOCALIZE:
				fm_log_u("skip localize=", s_write_arg);
				break;
			case CMD_SET_MIIINFO:
			{
				char path[128];
				profile_path(path, sizeof(path), "miiinfo.bin");
				fm_io_write(path, d, s_write_len, false);
				fm_log("saved miiinfo.bin");
				break;
			}
			case CMD_UNPAIR:
				fm_log("unpair: game requested, purging user data");
				clear_unpaired_state();
				break;
			default:
				break;
			}
			s_write_len = 0;
		}

		uint64_t now_ms()
		{
			return TicksToMilliseconds(GetOsTimeTicks());
		}
	} // namespace

	void meter_set_profile(const char* dir, const fm_route_info* ri)
	{
		std::snprintf(s_dir, sizeof(s_dir), "%s", dir ? dir : "wiiu/fake_meter/users/u00000000");
		s_account_id = ri ? ri->account_id : 0;
		s_save_data_id = ri ? ri->save_data_id : 0;
		s_samu_registered = ri ? ri->samu_registered : false;
		s_stale_pair = ri ? ri->stale_pair : false;
		s_route_ok = ri ? ri->step0_found : false;
		s_unpaired_cleared = false;
	}

	bool meter_route_ready()
	{
		return s_route_ok;
	}

	void meter_init()
	{
		s_q_head = s_q_tail = 0;
		s_q_count.store(0);
		s_connected.store(false);
		s_reading = false;
		s_days = 0;
		s_has_ids = false;
		s_unpaired_cleared = false;
		s_seen_steps06 = false;
		s_has_new_data = false;
		s_answer_session.store(false);
		s_poll_count = 0;
		s_last_poll_ms = 0;
		s_prev_connect_ms.store(0);
		s_overlay_live.store(false);
		s_silence_rest = false;
		s_probe_unowned = false;
		s_ident_rejects = 0;
		s_force_intercept = false;
		s_saw_ident = s_saw_other = s_saw_write = false;

		s_tz_known = false;
		s_tz_rev = 0;
		if (!tz_load())
			fm_log("console_tz.txt not found (will estimate once)");

		load_sync_state();

		if (s_route_ok)
			sweep_stale_accounts();

		if (s_route_ok && s_stale_pair)
		{
			clear_unpaired_state();
			s_unpaired_cleared = true;
			return;
		}
		load_ids();
		if (s_has_ids && s_save_data_id && be32(s_user) != s_save_data_id)
		{
			s_has_ids = false;
			fm_log("init: saveDataID mismatch, treat unpaired");
		}
	}

	void meter_on_connect()
	{
		uint64_t t = now_ms();
		uint64_t prev = s_prev_connect_ms.load();
		if (prev && t > prev && (t - prev) > POLL_RESET_GAP_MS)
		{
			s_poll_count = 0;
			s_last_poll_ms = 0;
		}
		s_prev_connect_ms.store(t);

		s_connected.store(true);
		s_q_head = s_q_tail = 0;
		s_q_count.store(0);
		s_reading = false;
		s_seen_steps06 = false;
		s_answer_session.store(false);
		s_silence_rest = false;
		s_saw_ident = s_saw_other = s_saw_write = false;
		fm_overlay_init();

		bool need_pair = !s_has_ids;

		if (s_probe_unowned)
		{
			s_answer_session.store(true);
			fm_overlay_text("Identifying meter...");
			s_overlay_live.store(true);
			fm_log("connect: probe mode, answering as unowned");
			SleepMs(SYNC_PRE_DELAY_MS);
			uint8_t b = IRCU_ACK_FINAL;
			queue_ircu(&b, 1, 4);
			return;
		}

		bool answer = false;
		if (need_pair)
		{
			answer = true;
		}
		else
		{
			uint32_t interval = s_poll_count < POLL_FAST_MAX ? POLL_FAST_MS : POLL_SLOW_MS;
			bool due = (!s_last_poll_ms) || (t >= s_last_poll_ms && (t - s_last_poll_ms) >= interval);
			if (due)
			{
				parse_meter_data();
				s_last_poll_ms = t;
				s_poll_count++;
				fm_log_u("poll new=", s_has_new_data ? 1u : 0u);
				fm_log_u("poll count=", static_cast<uint32_t>(s_poll_count));
			}
			answer = s_has_new_data;
		}
		s_answer_session.store(answer);

		if (!answer)
		{
			if (s_poll_count <= 1)
			{
				fm_overlay_text("No new data, waiting for phone upload...");
				s_overlay_live.store(true);
			}
			fm_log("connect: silent (no new data)");
			return;
		}

		fm_overlay_text(need_pair ? "Pairing Fit Meter..." : "New data received, transferring data...");
		s_overlay_live.store(true);
		fm_log(need_pair ? "connect: pairing, pre-delay" : "connect: new data, pre-delay");
		SleepMs(SYNC_PRE_DELAY_MS);

		uint8_t b = IRCU_ACK_FINAL;
		queue_ircu(&b, 1, 4);
		fm_log(s_has_ids ? "connect: paired" : "connect: unpaired");
	}

	void meter_on_disconnect()
	{
		if (s_connected.load() && s_seen_steps06 && s_has_ids)
		{
			save_sync_state();
		}

		if (s_saw_ident && !s_saw_other && !s_saw_write)
		{
			s_ident_rejects++;
			fm_log_u("disconnect: identity-only session, rejects=", static_cast<uint32_t>(s_ident_rejects));
			if (s_ident_rejects >= 2 && !s_probe_unowned)
			{
				s_probe_unowned = true;
				fm_log("rejects >= 2: probe mode armed");
			}
		}
		else if (s_saw_other || s_saw_write)
		{
			if (s_probe_unowned || s_ident_rejects)
				fm_log("session accepted: probe mode off");
			s_probe_unowned = false;
			s_ident_rejects = 0;
		}
		s_saw_ident = s_saw_other = s_saw_write = false;

		s_connected.store(false);
		s_reading = false;
		s_q_head = s_q_tail = 0;
		s_q_count.store(0);
		if (s_answer_session.load())
		{
			fm_overlay_blank();
			s_overlay_live.store(false);
		}
		s_answer_session.store(false);
	}

	void meter_check_on_exit()
	{
		if (!s_route_ok || !s_account_id)
			return;

		fm_route_info ri{};
		if (!fm_route_probe_one(s_account_id, &ri))
		{
			fm_log("exit: Step0 unreadable, skip check");
			return;
		}
		if (ri.stale_pair && !s_unpaired_cleared)
		{
			fm_log("exit: meter deleted in game, purging current account");
			clear_unpaired_state();
			s_unpaired_cleared = true;
		}
	}

	void meter_idle_tick()
	{
		if (!s_overlay_live.load())
			return;
		uint64_t prev = s_prev_connect_ms.load();
		if (!prev)
			return;
		if (s_connected.load() && s_answer_session.load())
			return;
		uint64_t now = now_ms();
		if (now < prev || (now - prev) < IDLE_CLEAR_MS)
			return;

		fm_overlay_blank();
		s_overlay_live.store(false);
		s_poll_count = 0;
		s_last_poll_ms = 0;
		fm_log("idle: no connect 8s, overlay cleared");
	}

	bool meter_is_connected()
	{
		return s_connected.load() && s_answer_session.load();
	}

	bool meter_has_data()
	{
		return s_q_count.load() > 0;
	}

	uint16_t meter_pop_reply(uint8_t* out, uint16_t out_size)
	{
		uint8_t cnt = s_q_count.load();
		if (!cnt)
			return 0;
		uint16_t n = s_q_len[s_q_head];
		if (n > out_size)
			n = out_size;
		std::memcpy(out, s_q[s_q_head], n);
		s_q_head = static_cast<uint8_t>((s_q_head + 1) % Q_SLOTS);
		s_q_count.store(static_cast<uint8_t>(cnt - 1));
		return n;
	}

	void meter_on_host_packet(const uint8_t* packet, uint16_t len)
	{
		const uint8_t* pl = nullptr;
		uint16_t plen = parse_packet(packet, len, &pl);
		if (!plen)
			return;

		uint8_t t = pl[0];

		if (t == IRCU_RETRANSMIT)
		{
			if (s_last_reply_len)
				queue_push(s_last_reply, s_last_reply_len);
			return;
		}

		if (t == IRCU_SEND && plen >= 4)
		{
			if (s_silence_rest)
				return;
			uint8_t cmd = pl[1];
			uint16_t arg = static_cast<uint16_t>((pl[2] << 8) | pl[3]);
			s_session = packet[1];
			if (cmd & 0x80)
			{
				s_saw_write = true;
				s_write_cmd = cmd;
				s_write_arg = arg;
				s_write_len = 0;
				queue_ack(false, 0);
			}
			else
			{
				if (cmd == CMD_IDENT)
				{
					s_saw_ident = true;
					meter_refresh_route();
				}
				else
				{
					s_saw_other = true;
				}
				build_read(cmd, arg);
				fm_log_u("read cmd=", static_cast<uint32_t>(cmd));
				fm_log_u("read arg=", static_cast<uint32_t>(arg));
				send_next_chunk();
			}
			return;
		}

		if (t == IRCU_WAIT_ACK || t == IRCU_WAIT_ACK_FIN)
		{
			uint16_t n = static_cast<uint16_t>(plen - 1);
			if (static_cast<uint32_t>(s_write_len) + n <= sizeof(s_write_buf))
			{
				std::memcpy(s_write_buf + s_write_len, pl + 1, n);
				s_write_len = static_cast<uint16_t>(s_write_len + n);
			}
			else
			{
				fm_log_u("write overflow cmd=", static_cast<uint32_t>(s_write_cmd));
				s_write_len = 0;
			}
			bool final = (t == IRCU_WAIT_ACK_FIN);
			queue_ack(final, 0);
			if (final)
				apply_write();
			return;
		}

		if (t == IRCU_ACK)
		{
			if (s_reading && !s_read_final)
				send_next_chunk();
			return;
		}

		if (t == IRCU_ACK_FINAL)
		{
			if (s_reading && s_read_final)
			{
				fm_log_u("read done cmd=", static_cast<uint32_t>(s_read_cmd));
				if (s_read_cmd == CMD_STEPS)
					s_seen_steps06 = true;
				uint8_t b = IRCU_ACK_FINAL;
				queue_ircu(&b, 1, 4);
				s_reading = false;
			}
			return;
		}
	}
}
