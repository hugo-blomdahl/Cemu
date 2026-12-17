#pragma once
#include <cstdint>

namespace FakeMeter::Internal
{
	constexpr const char* FM_DIR = "wiiu/fake_meter";
	constexpr uint16_t METER_MAX_PACKET = 0x208;

	struct fm_route_info
	{
		uint32_t account_id;
		uint32_t save_data_id;
		uint32_t samuid;
		bool samu_registered;
		bool paired_flag;
		bool step0_found;
		char mii_name[12];
		uint32_t title_hi;
		uint32_t title_lo;
		bool ids_valid;
		bool x90_present;
		bool stale_pair;
		uint64_t step0_mtime;
	};

	// File I/O (relative to <UserData>/sdcard/)
	void fm_io_reset();
	bool fm_io_read(const char* rel, void* buf, uint32_t cap, uint32_t* out_len);
	bool fm_io_write(const char* rel, const void* buf, uint32_t len, bool append);
	bool fm_io_mkdir(const char* rel);
	bool fm_io_remove(const char* rel);
	void fm_log(const char* msg);
	void fm_log_u(const char* tag, uint32_t value);

	// Overlay notifications
	void fm_overlay_init();
	void fm_overlay_text(const char* text);
	void fm_overlay_blank();

	// Config / compatibility helpers
	bool fm_day_abs();
	int fm_lang();
	void fm_capture_pt_reset_rejects();

	// Account / Step0.dat routing
	bool fm_route_probe(fm_route_info* out);
	bool fm_route_probe_one(uint32_t account, fm_route_info* out);
	int fm_route_stale_accounts(uint32_t* out, int max);
	void fm_route_write_states();
	bool fm_route_find_by_saveid(uint32_t save_id, uint32_t* out_account);
	int fm_route_pairstate(uint32_t account);
	void fm_route_idmap_update(uint32_t account, uint32_t save_id, int state);

	// Protocol state machine (ported from Neverends4/FakeMeter plugin/src/meter.c)
	void meter_set_profile(const char* dir, const fm_route_info* ri);
	bool meter_route_ready();
	void meter_init();
	void meter_on_connect();
	void meter_on_disconnect();
	void meter_check_on_exit();
	void meter_idle_tick();
	bool meter_has_data();
	bool meter_is_connected();
	void meter_on_host_packet(const uint8_t* packet, uint16_t len);
	uint16_t meter_pop_reply(uint8_t* out, uint16_t out_size);
}
