#include "stdafx.h"
#include <commctrl.h>
#include <string>
#include <map>
#include <mutex>
#include "backup.h"
#include <chrono>
#include <cmath>
#include "listening.h"
#include <algorithm>
#include <vector>
#include <fstream>
#include "../../pfc/filetimetools.h"
#include "resource.h"
#include <SDK/coreDarkMode.h>

namespace {

// ============================================================================
// CONSTANTS AND CONFIGURATION
// ============================================================================

static const GUID guid_wrapped_index = { 0x6e2a7f5a, 0x1f7c, 0x4a1b, { 0x8a, 0x3d, 0x2e, 0x5f, 0x60, 0x70, 0x80, 0x90 } };
static const GUID guid_wrapped_mainmenu = { 0xcd3a4b5c, 0x2e6d, 0x4f8e, { 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6, 0x07, 0x18 } };

static const GUID history_id = {0x88ba9df2,0xd615,0x4eaa,{0x85,0x78,0x96,0x43,0x38,0x12,0x37,0xe1}};
static bool legacy_ready = false, history_ready = false;
static const char strWrappedPinTo[] = "%artist% - %title%";
// The SDK takes a duration for unmatched items. Keep timestamp addition in range.
static constexpr t_filetimestamp retentionPeriod = 10000ULL * 366 * 86400 * 10000000;
static std::mutex history_write;

// ============================================================================
// DATA STRUCTURES
// ============================================================================

using wrapped_record_t = track_record<pfc::string8>;

struct stat_entry_t {
	pfc::string8 name;
	uint64_t plays;
	double time;
};

struct wrapped_report_data_t {
	std::vector<wrapped_record_t> top_tracks;
	std::vector<stat_entry_t> top_artists;
	std::vector<stat_entry_t> top_albums;
	pfc::string8 period;
	uint64_t global_plays = 0;
	double global_time = 0;
	pfc::string8 text_report;
};

// ============================================================================
// METADB INDEX CLIENT
// ============================================================================

class wrapped_index_client_impl : public metadb_index_client {
public:
	explicit wrapped_index_client_impl(const char* format) {
		static_api_ptr_t<titleformat_compiler>()->compile_force(m_keyObj, format);
	}
	
	metadb_index_hash transform(const file_info& info, const playable_location& location) override {
		pfc::string_formatter str;
		m_keyObj->run_simple(location, &info, str);
		return metadb_index_client::from_md5(static_api_ptr_t<hasher_md5>()->process_single_string(str));
	}
	
private:
	titleformat_object::ptr m_keyObj;
};

static wrapped_index_client_impl* get_client(bool legacy = false) {
	static service_impl_single_t<wrapped_index_client_impl> old(strWrappedPinTo);
	static service_impl_single_t<wrapped_index_client_impl> current("%artist%$char(31)%title%$char(31)%album%");
	return legacy ? &old : &current;
}

static metadb_index_manager::ptr theAPI() {
	return metadb_index_manager::get();
}

// ============================================================================
// STORAGE OPERATIONS
// ============================================================================

static uint32_t local_year() {
	SYSTEMTIME now;
	GetLocalTime(&now);
	return now.wYear;
}

using history_t = std::map<uint32_t, wrapped_record_t>;

// Year zero holds undated totals. Only restore can repopulate missing legacy records.
static history_t decode_history(const void* bytes, size_t size, bool legacy) {
	history_t result;
	stream_reader_formatter_simple_ref<false> reader(bytes, size);
	auto field = [&](pfc::string8& value) {
		uint32_t length;
		reader >> length;
		if (length > reader.get_remaining() || length > 1024 * 1024) throw exception_io_data();
		if (!length) return;
		std::string text(length, 0);
		reader.read_raw(text.data(), length);
		if (text.find(char(0)) != std::string::npos ||
			!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(length), nullptr, 0))
			throw exception_io_data();
		value = text.c_str();
	};
	uint32_t version = 1, count = 1;
	if (!legacy) {
		reader >> version >> count;
		if ((version != 1 && version != 2) || !count || count > 9999) throw exception_io_data();
	}
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t year = 0;
		if (!legacy) {
			reader >> year;
			if (!year || year > 9999 || result.count(year)) throw exception_io_data();
		}
		auto& rec = result[year];
		reader >> rec.play_count >> rec.total_time >> rec.last_played;
		field(rec.artist);
		field(rec.title);
		if (!legacy || reader.get_remaining()) field(rec.album);
		if (version == 2) field(rec.album_artist);
		if (rec.total_time > 1e12) throw exception_io_data();
		if (!std::isfinite(rec.total_time) || rec.total_time < 0) {
			if (!legacy) throw exception_io_data();
			rec.total_time = 0;
		}
		if (rec.album.is_empty()) rec.album = "Unknown Album";
	}
	if (reader.get_remaining()) throw exception_io_data();
	return result;
}

static history_t read_history(metadb_index_hash hash, bool legacy) {
	mem_block_container_impl temp;
	theAPI()->get_user_data(legacy ? guid_wrapped_index : history_id, hash, temp);
	if (!temp.get_size()) return {};
	return decode_history(temp.get_ptr(), temp.get_size(), legacy);
}

static void write_history(metadb_index_hash hash, const history_t& history) {
	stream_writer_formatter_simple<false> writer;
	writer << uint32_t(2) << uint32_t(history.size());
	for (const auto& [year, rec] : history) {
		writer << year << rec.play_count << rec.total_time << rec.last_played
			<< rec.artist << rec.title << rec.album << rec.album_artist;
	}
	theAPI()->set_user_data(history_id, hash, writer.m_buffer.get_ptr(), writer.m_buffer.get_size());
}

// ============================================================================
// INITIALIZATION
// ============================================================================

class wrapped_init : public init_stage_callback {
public:
	void on_init_stage(t_uint32 stage) override {
		if (stage == init_stages::before_config_read) {
			try {
				theAPI()->add(get_client(true), guid_wrapped_index, retentionPeriod);
				legacy_ready = true;
			} catch (std::exception const& e) {
				FB2K_console_formatter() << "[Wrapped] Legacy index unavailable: " << e;
			}
			try {
				theAPI()->add(get_client(), history_id, retentionPeriod);
				history_ready = true;
			} catch (std::exception const& e) {
				FB2K_console_formatter() << "[Wrapped] Init failure: " << e;
			}
		}
	}
};
static service_factory_single_t<wrapped_init> g_wrapped_init;

// ============================================================================
// PLAYBACK STATISTICS COLLECTION
// ============================================================================

static double clock_seconds() {
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// Both playback services run on the main thread. Pin a session to its start year
// and first saved identity, even if metadata changes during playback.
struct session {
	metadb_handle_ptr item;
	listening_timer timer;
	uint32_t year = 0;
	metadb_index_hash hash = 0;
	bool qualified = false, counted = false;

	void flush(bool periodic = false) noexcept {
		if (!history_ready || !qualified) return;
		double delta = timer.pending(clock_seconds());
		if (counted && (delta <= 0 || (periodic && delta < 30))) return;
		try {
			if (!counted && !get_client()->hashHandle(item, hash)) return;
			std::lock_guard<std::mutex> lock(history_write);
			auto history = read_history(hash, false);
			auto& rec = history[year];
			if (!counted) {
				auto field = [&](const char* format, pfc::string8& value) {
					titleformat_object::ptr fmt;
					titleformat_compiler::get()->compile_force(fmt, format);
					item->format_title(nullptr, value, fmt, nullptr);
				};
				field("$if2(%artist%,Unknown Artist)", rec.artist);
				field("$if2(%title%,Unknown Title)", rec.title);
				field("$if2(%album%,Unknown Album)", rec.album);
				field("$if2(%album artist%,Unknown Artist)", rec.album_artist);
				if (rec.play_count == UINT32_MAX) throw exception_io_data();
				++rec.play_count;
				rec.last_played = filetimestamp_from_system_timer();
			}
			rec.total_time += delta;
			write_history(hash, history);
			counted = true;
			timer.saved += delta;
		} catch (std::exception const& e) {
			FB2K_console_formatter() << "[Wrapped] Save failed: " << e;
		}
	}
};

static session active, previous;
class playback_events : public play_callback_static {
	void finish() {
		if (active.item.is_empty()) return;
		active.timer.pause(clock_seconds(), true);
		active.flush();
		previous = active;
		active = session{};
	}
public:
	unsigned get_flags() override {
		return flag_on_playback_new_track | flag_on_playback_stop | flag_on_playback_pause | flag_on_playback_time;
	}
	void on_playback_new_track(metadb_handle_ptr track) override {
		finish();
		active.item = track;
		active.year = local_year();
		active.timer.pause(clock_seconds(), playback_control::get()->is_paused());
	}
	void on_playback_stop(play_control::t_stop_reason reason) override {
		finish();
		if (reason == play_control::stop_reason_shutting_down) previous = session{};
	}
	void on_playback_pause(bool paused) override {
		active.timer.pause(clock_seconds(), paused);
		if (paused) active.flush();
	}
	void on_playback_time(double) override { active.flush(true); }
	void on_playback_starting(play_control::t_track_command, bool) override {}
	void on_playback_seek(double) override {}
	void on_playback_edited(metadb_handle_ptr) override {}
	void on_playback_dynamic_info(const file_info&) override {}
	void on_playback_dynamic_info_track(const file_info&) override {}
	void on_volume_change(float) override {}
};
static play_callback_static_factory_t<playback_events> playback_factory;

class wrapped_stats_collector : public playback_statistics_collector {
public:
	void on_item_played(metadb_handle_ptr item) override {
		// Short tracks may qualify at EOF after the stop notification.
		const bool repeat = !active.qualified && active.item == item && previous.item == item && !previous.qualified &&
			late_repeat(previous.timer.elapsed, active.timer.pending(clock_seconds()) + active.timer.saved, item->get_length());
		auto& play = active.item == item && !repeat ? active : previous;
		if (play.item != item || play.qualified) return;
		play.qualified = true;
		play.flush();
	}
};
static service_factory_single_t<wrapped_stats_collector> g_wrapped_stats_collector;

// ============================================================================
// UTILITY FUNCTIONS
// ============================================================================

static pfc::string8 format_duration(double seconds) {
	pfc::string_formatter out;
	uint64_t h = static_cast<uint64_t>(seconds / 3600);
	int m = (int)((seconds - h * 3600) / 60);
	int s = (int)(seconds - h * 3600 - m * 60);
	if (h > 0) out << h << "h ";
	if (m > 0 || h > 0) out << m << "m ";
	out << s << "s";
	return out.c_str();
}

static void copy_to_clipboard(HWND wnd, const char* text) {
	if (!OpenClipboard(wnd)) return;
	
	EmptyClipboard();
	pfc::stringcvt::string_wide_from_utf8 wtext(text);
	size_t size = (wtext.length() + 1) * sizeof(wchar_t);
	HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, size);
	
	if (hMem) {
		void* pMem = GlobalLock(hMem);
		if (pMem) {
			memcpy(pMem, wtext.get_ptr(), size);
			GlobalUnlock(hMem);
			SetClipboardData(CF_UNICODETEXT, hMem);
		}
	}
	
	CloseClipboard();
}

static pfc::string8 escape_html(const char* in) {
	pfc::string8 out;
	while (*in) {
		char c = *in;
		switch (c) {
		case '<': out += "&lt;"; break;
		case '>': out += "&gt;"; break;
		case '&': out += "&amp;"; break;
		case '\"': out += "&quot;"; break;
		case '\'': out += "&apos;"; break;
		default: out.add_byte(c); break;
		}
		in++;
	}
	return out;
}

// ============================================================================
// WEB REPORT GENERATION
// ============================================================================

static void generate_web_wrapped(const wrapped_report_data_t& data) {
	pfc::string_formatter html;
	
	html << "<!DOCTYPE html>\n<html lang='en'>\n<head>\n";
	html << "<meta charset='UTF-8'>\n";
	html << "<meta name='viewport' content='width=device-width, initial-scale=1.0'>\n";
	html << "<title>foobar2000 wrapped</title>\n";
	html << "<link href='https://fonts.googleapis.com/css2?family=Bebas+Neue&family=Oswald:wght@400;700&family=Space+Mono:wght@400;700&family=Inter:wght@200;400;900&display=swap' rel='stylesheet'>\n";
	html << "<style>\n";
	html << "* { margin: 0; padding: 0; box-sizing: border-box; }\n";
	html << "body { font-family: 'Inter', sans-serif; background: #000; color: #fff; overflow-wrap: anywhere; }\n";
	html << ".container { max-width: 1400px; margin: 0 auto; padding: 40px 30px; }\n";
	html << ".header { margin-bottom: 50px; }\n";
	html << ".header h1 { font-family: 'Bebas Neue', sans-serif; font-size: clamp(3rem, 10vw, 8rem); font-weight: 400; letter-spacing: 0.05em; line-height: 0.9; margin-bottom: 10px; }\n";
	html << ".header .year { font-family: 'Space Mono', monospace; font-size: clamp(1rem, 3vw, 1.5rem); opacity: 0.65; border-left: 3px solid #fff; padding-left: 20px; }\n";
	html << ".section { margin-bottom: 60px; position: relative; }\n";
	html << ".section-title { font-family: 'Oswald', sans-serif; font-size: clamp(1.5rem, 4vw, 3rem); font-weight: 700; text-transform: uppercase; letter-spacing: 0.05em; margin-bottom: 30px; position: relative; display: inline-block; }\n";
	html << ".section-title::after { content: ''; position: absolute; bottom: -8px; left: 0; width: 60px; height: 4px; background: #fff; }\n";
	html << ".stats-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(min(100%, 300px), 1fr)); gap: 2px; background: #fff; border: 2px solid #fff; }\n";
	html << ".stat-box { background: #000; padding: 32px 12px; container-type: inline-size; text-align: center; border: none; transition: all 0.3s ease; }\n";
	html << ".stat-box:hover { background: #fff; color: #000; }\n";
	html << ".stat-number { font-family: 'Bebas Neue', sans-serif; font-size: clamp(2rem, 6vw, 5rem); font-size: clamp(1.25rem, 15cqi, 6rem); font-weight: 400; line-height: 1; margin-bottom: 12px; letter-spacing: 0.05em; }\n";
	html << ".stat-label { font-family: 'Space Mono', monospace; font-size: 0.9rem; text-transform: uppercase; letter-spacing: 2px; opacity: 0.65; }\n";
	html << ".top-list { border: 2px solid #fff; padding: 30px; }\n";
	html << ".highlight-item { padding: 35px 0; border-bottom: 2px solid #fff; margin-bottom: 25px; }\n";
	html << ".highlight-label { font-family: 'Space Mono', monospace; font-size: 0.8rem; text-transform: uppercase; letter-spacing: 2px; opacity: 0.65; margin-bottom: 15px; }\n";
	html << ".highlight-name { font-family: 'Bebas Neue', sans-serif; font-size: clamp(2.5rem, 6vw, 5rem); font-weight: 400; line-height: 1; margin-bottom: 12px; letter-spacing: 0.05em; }\n";
	html << ".highlight-stats { font-family: 'Space Mono', monospace; font-size: 1.1rem; opacity: 0.65; }\n";
	html << ".list-item { display: grid; grid-template-columns: 60px minmax(0, 1fr) minmax(0, max-content); gap: 20px; align-items: center; padding: 18px 0; border-bottom: 1px solid rgba(255, 255, 255, 0.1); transition: all 0.2s ease; }\n";
	html << ".list-item:last-child { border-bottom: none; }\n";
	html << ".list-item:hover { background: rgba(255, 255, 255, 0.02); padding-left: 15px; margin-left: -15px; padding-right: 15px; margin-right: -15px; }\n";
	html << ".item-rank { font-family: 'Oswald', sans-serif; font-size: 2rem; font-weight: 700; opacity: 0.55; }\n";
	html << ".item-info h3 { font-family: 'Oswald', sans-serif; font-size: 1.4rem; font-weight: 600; margin-bottom: 5px; }\n";
	html << ".item-info p { font-family: 'Space Mono', monospace; font-size: 0.85rem; opacity: 0.65; }\n";
	html << ".item-count { font-family: 'Oswald', sans-serif; font-size: 1.6rem; font-weight: 700; text-align: right; }\n";
	html << ".item-count span { display: block; font-family: 'Space Mono', monospace; font-size: 0.65rem; font-weight: 400; opacity: 0.65; margin-top: 3px; }\n";
	html << ".footer { text-align: center; padding: 40px 0 25px; margin-top: 60px; }\n";
	html << ".footer-logo { margin-bottom: 15px; }\n";
	html << ".footer-logo img { opacity: 0.6; transition: opacity 0.3s ease; }\n";
	html << ".footer-logo img:hover { opacity: 1; }\n";
	html << ".footer p { font-family: 'Space Mono', monospace; font-size: 0.85rem; opacity: 0.65; }\n";
	html << "@media (max-width: 768px) { .list-item { grid-template-columns: 40px minmax(0, 1fr) minmax(0, max-content); gap: 15px; } .item-rank { font-size: 1.5rem; } .item-info h3 { font-size: 1.1rem; } .item-count { font-size: 1.3rem; } }\n";
	html << ".highlight-item:only-child { border: 0; margin: 0; padding: 0; }\n";
	html << "@media (max-width: 540px) { .container { padding: 24px 14px; } .header h1 { font-size: 13vw; } .top-list { padding: 16px; } .list-item { grid-template-columns: 32px minmax(0, 1fr); gap: 6px 10px; } .item-count { grid-column: 2; text-align: left; font-size: 1rem; } .item-count span { display: inline; } .section { margin-bottom: 36px; } }\n";
	html << "@media (prefers-reduced-motion: reduce) { * { transition: none !important; } }\n";
	html << "</style>\n</head>\n<body>\n";
	
	html << "<div class='container'>\n";
	html << "<header class='header'>\n<h1>foobar2000<br>wrapped</h1>\n<p class='year'>" << escape_html(data.period) << " playback stats</p>\n</header>\n";

	html << "<section class='section'>\n<div class='stats-grid'>\n";
	html << "<div class='stat-box'><div class='stat-number'>" << data.global_plays << "</div><div class='stat-label'>Plays</div></div>\n";
	html << "<div class='stat-box'><div class='stat-number'>" << format_duration(data.global_time) << "</div><div class='stat-label'>Listening time</div></div>\n";
	html << "<div class='stat-box'><div class='stat-number'>" << data.top_artists.size() << "</div><div class='stat-label'>Artists</div></div>\n";
	html << "</div>\n</section>\n";

	if (!data.global_plays) {
		html << "<p class='highlight-stats'>No plays recorded for this period.</p>\n";
	} else {
		html << "<section class='section'>\n<h2 class='section-title'>Top Artists</h2>\n<div class='top-list'>\n";
		if (data.top_artists.size() > 0) {
			pfc::string8 name = data.top_artists[0].name;
			if (name.is_empty()) name = "Unknown Artist";
			html << "<div class='highlight-item'>\n<div class='highlight-label'>01 &middot; Most Played</div>\n";
			html << "<div class='highlight-name'>" << escape_html(name) << "</div>\n";
			html << "<div class='highlight-stats'>" << data.top_artists[0].plays << (data.top_artists[0].plays == 1 ? " play" : " plays") << "</div>\n</div>\n";
		}
		for (size_t i = 1; i < (std::min)(data.top_artists.size(), (size_t)10); ++i) {
			pfc::string8 name = data.top_artists[i].name;
			if (name.is_empty()) name = "Unknown Artist";
			html << "<div class='list-item'>\n<div class='item-rank'>";
			if (i < 9) html << "0";
			html << i + 1 << "</div>\n<div class='item-info'><h3>" << escape_html(name) << "</h3></div>\n";
			html << "<div class='item-count'>" << data.top_artists[i].plays << "\n<span>" << (data.top_artists[i].plays == 1 ? "PLAY" : "PLAYS") << "</span></div>\n</div>\n";
		}
		html << "</div>\n</section>\n";

		html << "<section class='section'>\n<h2 class='section-title'>Top Albums</h2>\n<div class='top-list'>\n";
		if (data.top_albums.size() > 0) {
			pfc::string8 name = data.top_albums[0].name;
			if (name.is_empty()) name = "Unknown Album";
			html << "<div class='highlight-item'>\n<div class='highlight-label'>01 &middot; Most Played</div>\n";
			html << "<div class='highlight-name'>" << escape_html(name) << "</div>\n";
			html << "<div class='highlight-stats'>" << data.top_albums[0].plays << (data.top_albums[0].plays == 1 ? " play" : " plays") << "</div>\n</div>\n";
		}
		for (size_t i = 1; i < (std::min)(data.top_albums.size(), (size_t)10); ++i) {
			pfc::string8 name = data.top_albums[i].name;
			if (name.is_empty()) name = "Unknown Album";
			html << "<div class='list-item'>\n<div class='item-rank'>";
			if (i < 9) html << "0";
			html << i + 1 << "</div>\n<div class='item-info'><h3>" << escape_html(name) << "</h3></div>\n";
			html << "<div class='item-count'>" << data.top_albums[i].plays << "\n<span>" << (data.top_albums[i].plays == 1 ? "PLAY" : "PLAYS") << "</span></div>\n</div>\n";
		}
		html << "</div>\n</section>\n";

		html << "<section class='section'>\n<h2 class='section-title'>Top Tracks</h2>\n<div class='top-list'>\n";
		if (data.top_tracks.size() > 0) {
			auto const& rec = data.top_tracks[0];
			html << "<div class='highlight-item'>\n<div class='highlight-label'>01 &middot; Most Played</div>\n";
			html << "<div class='highlight-name'>" << escape_html(rec.title) << "</div>\n";
			html << "<div class='highlight-stats'>" << escape_html(rec.artist) << " &middot; " << escape_html(rec.album) << " &middot; " << rec.play_count << (rec.play_count == 1 ? " play" : " plays") << "</div>\n</div>\n";
		}
		for (size_t i = 1; i < (std::min)(data.top_tracks.size(), (size_t)10); ++i) {
			auto const& rec = data.top_tracks[i];
			html << "<div class='list-item'>\n<div class='item-rank'>";
			if (i < 9) html << "0";
			html << i + 1 << "</div>\n<div class='item-info'>\n<h3>" << escape_html(rec.title) << "</h3>\n";
			html << "<p>" << escape_html(rec.artist) << " &middot; " << escape_html(rec.album) << "</p>\n</div>\n";
			html << "<div class='item-count'>" << rec.play_count << "\n<span>" << (rec.play_count == 1 ? "PLAY" : "PLAYS") << "</span></div>\n</div>\n";
		}
		html << "</div>\n</section>\n";
	}

	html << "<footer class='footer'>\n";
	html << "<div class='footer-logo'><a href='https://www.foobar2000.org/' title='foobar2000 homepage'>";
	html << "<img src='https://www.foobar2000.org/button.png' alt='foobar2000 audio player' width='88' height='31' /></a></div>\n";
	html << "<p>Generated by foobar2000 wrapped</p>\n</footer>\n";

	html << "</div>\n</body>\n</html>";

	pfc::string8 path;
	if (!uGetTempPath(path)) path = "C:\\";
	path += "wrapped_report.html";

	pfc::stringcvt::string_wide_from_utf8 wpath(path);
	std::ofstream f(wpath.get_ptr(), std::ios::binary);
	if (f.is_open()) {
		static const unsigned char bom[] = { 0xEF, 0xBB, 0xBF };
		f.write((const char*)bom, sizeof(bom));
		f.write(html.c_str(), html.length());
		f.close();
		uShellExecute(nullptr, "open", path, nullptr, nullptr, SW_SHOWNORMAL);
	}
}

// Write beside the destination so a failed save leaves any prior backup intact.
static std::mutex backup_operation;

static void save_backup(const std::wstring& path) {
	wrapped_backup::archive archive;
	for (bool legacy : {true, false}) {
		const auto& id = legacy ? guid_wrapped_index : history_id;
		pfc::list_t<metadb_index_hash> hashes;
		theAPI()->get_all_hashes(id, hashes);
		for (size_t i = 0; i < hashes.get_count(); ++i) {
			mem_block_container_impl data;
			theAPI()->get_user_data(id, hashes[i], data);
			if (!data.get_size()) continue;
			decode_history(data.get_ptr(), data.get_size(), legacy);
			archive.add(legacy, hashes[i], data.get_ptr(), data.get_size());
		}
	}
	auto bytes = archive.finish();
	const auto temp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
	HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create the backup file.");
	DWORD written = 0;
	bool ok = WriteFile(file, bytes.data(), DWORD(bytes.size()), &written, nullptr) &&
		written == bytes.size() && FlushFileBuffers(file);
	CloseHandle(file);
	if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
		DeleteFileW(temp.c_str());
		throw std::runtime_error("Cannot finish saving the backup.");
	}
}

static size_t restore_backup(const std::wstring& path) {
	std::ifstream file(path.c_str(), std::ios::binary | std::ios::ate);
	if (!file) throw std::runtime_error("Cannot open the backup.");
	const std::streamoff length = file.tellg();
	wrapped_backup::require(length >= 16 && length <= wrapped_backup::limit);
	std::string bytes(size_t(length), 0);
	file.seekg(0);
	wrapped_backup::require(bool(file.read(bytes.data(), length)));

	// Validate every payload before the first write. A retry after an I/O
	// failure is safe because only absent keys and absent years are inserted.
	wrapped_backup::visit(bytes, [](bool legacy, uint64_t, std::string_view data) {
		decode_history(data.data(), data.size(), legacy);
	});
	size_t added = 0;
	wrapped_backup::visit(bytes, [&](bool legacy, uint64_t hash, std::string_view data) {
		auto incoming = decode_history(data.data(), data.size(), legacy);
		std::lock_guard<std::mutex> lock(history_write);
		auto local = read_history(hash, legacy);
		const auto before = local.size();
		if (!restore_missing(local, incoming)) return;
		if (legacy) theAPI()->set_user_data(guid_wrapped_index, hash, data.data(), data.size());
		else write_history(hash, local);
		added += local.size() - before;
	});
	theAPI()->save_index_data(history_id);
	theAPI()->save_index_data(guid_wrapped_index);
	return added;
}

class history_task : public threaded_process_callback {
	std::wstring path;
	bool restore;
	pfc::string8 result;
public:
	history_task(const wchar_t* name, bool importing) : path(name), restore(importing) {}
	void run(threaded_process_status&, abort_callback&) override {
		try {
			std::unique_lock<std::mutex> operation(backup_operation, std::try_to_lock);
			if (!operation) throw std::runtime_error("Another history operation is running.");
			if (restore) {
				auto added = restore_backup(path);
				result << "Restored " << added << " missing records. Reopen Wrapped Stats to refresh.";
			} else {
				save_backup(path);
				result = "Listening history backed up.";
			}
		} catch (const std::exception& e) {
			result << (restore ? "Restore failed. " : "Backup failed. ") << e.what();
		}
	}
	void on_done(ctx_t, bool aborted) override {
		if (!aborted && !core_api::is_shutting_down()) popup_message::g_show(result, "Wrapped history");
	}
};

static void history_menu(HWND wnd) {
	HMENU menu = CreatePopupMenu();
	if (!menu) return;
	AppendMenuW(menu, MF_STRING, 1, L"Back up history...");
	AppendMenuW(menu, MF_STRING, 2, L"Restore missing history...");
	RECT rect;
	GetWindowRect(GetDlgItem(wnd, IDC_HISTORY), &rect);
	int choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, rect.left, rect.bottom, 0, wnd, nullptr);
	DestroyMenu(menu);
	if (!choice) return;
	const bool restore = choice == 2;
	pfc::string8 path;
	if (!restore) path = "Wrapped.wrapped";
	if (!uGetOpenFileName(wnd, "Wrapped history|*.wrapped", 0, "wrapped",
		restore ? "Restore missing history" : "Back up history", nullptr, path, !restore)) return;
	if (restore && MessageBoxW(wnd,
		L"Add missing tracks and years from this backup? Existing records will be kept.",
		L"Wrapped history", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
	active.flush();
	threaded_process::g_run_modeless(new service_impl_t<history_task>(
		pfc::stringcvt::string_wide_from_utf8(path).get_ptr(), restore),
		threaded_process::flag_show_delayed, core_api::get_main_window(),
		restore ? "Restoring Wrapped history" : "Backing up Wrapped history");
	EndDialog(wnd, IDOK);
}

// ============================================================================
// DIALOG IMPLEMENTATION
// ============================================================================

struct DlgContext {
	std::vector<wrapped_report_data_t> reports;
	wrapped_report_data_t* data;
	fb2k::CCoreDarkModeHooks hooks;
};

static void show_rankings(HWND wnd, const wrapped_report_data_t& data) {
	pfc::string_formatter summary;
	if (!data.global_plays) summary << "No plays for this period";
	else summary << data.global_plays << (data.global_plays == 1 ? " play" : " plays")
		<< "  \xC2\xB7  " << format_duration(data.global_time);
	SetDlgItemTextW(wnd, IDC_SUMMARY, pfc::stringcvt::string_wide_from_utf8(summary));

	const auto category = SendDlgItemMessageW(wnd, IDC_CATEGORY, CB_GETCURSEL, 0, 0);
	HWND list = GetDlgItem(wnd, IDC_RANKINGS);
	SendMessageW(list, WM_SETREDRAW, FALSE, 0);
	ListView_DeleteAllItems(list);
	while (ListView_DeleteColumn(list, 0)) {}

	RECT bounds{};
	GetClientRect(list, &bounds);
	RECT sizes{16, 0, 30, 0};
	MapDialogRect(wnd, &sizes);
	const int available = bounds.right - sizes.left - sizes.right;
	auto column = [&](int index, const wchar_t* title, int width, int align = LVCFMT_LEFT) {
		LVCOLUMNW col{};
		col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
		col.pszText = const_cast<wchar_t*>(title);
		col.cx = width;
		col.fmt = align;
		SendMessageW(list, LVM_INSERTCOLUMNW, index, (LPARAM)&col);
	};
	column(0, L"#", sizes.left);
	const bool tracks = category == 2;
	const int artistWidth = tracks ? available * 2 / 5 : 0;
	column(1, tracks ? L"Track" : category == 1 ? L"Artist / Album" : L"Artist", available - artistWidth);
	if (tracks) column(2, L"Artist", artistWidth);
	column(tracks ? 3 : 2, L"Plays", sizes.right, LVCFMT_RIGHT);

	const auto& entries = category == 1 ? data.top_albums : data.top_artists;
	const size_t count = tracks ? data.top_tracks.size() : entries.size();
	for (size_t i = 0; i < count && i < 10; ++i) {
		auto cell = [&](int index, const wchar_t* text) {
			LVITEMW item{};
			item.mask = LVIF_TEXT;
			item.iItem = static_cast<int>(i);
			item.iSubItem = index;
			item.pszText = const_cast<wchar_t*>(text);
			SendMessageW(list, index ? LVM_SETITEMW : LVM_INSERTITEMW, 0, (LPARAM)&item);
		};
		cell(0, std::to_wstring(i + 1).c_str());
		if (tracks) {
			const auto& track = data.top_tracks[i];
			cell(1, pfc::stringcvt::string_wide_from_utf8(track.title));
			cell(2, pfc::stringcvt::string_wide_from_utf8(track.artist));
			cell(3, std::to_wstring(track.play_count).c_str());
		} else {
			cell(1, pfc::stringcvt::string_wide_from_utf8(entries[i].name));
			cell(2, std::to_wstring(entries[i].plays).c_str());
		}
	}
	// Use the native row metrics at the current DPI, including the header.
	RECT first{};
	GetClientRect(list, &bounds);
	if (ListView_GetItemRect(list, 0, &first, LVIR_BOUNDS)) {
		const int rows = ListView_GetItemCount(list);
		const int delta = first.top + rows * (first.bottom - first.top) - bounds.bottom;
		if (delta) {
			const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
			RECT rect{};
			for (HWND control : {wnd, list}) {
				GetWindowRect(control, &rect);
				SetWindowPos(control, nullptr, 0, 0, rect.right - rect.left,
					rect.bottom - rect.top + delta, flags | SWP_NOMOVE);
			}
			for (int id : {IDC_VIEW_WEB, IDC_COPY_CLIPBOARD, IDC_HISTORY}) {
				HWND button = GetDlgItem(wnd, id);
				GetWindowRect(button, &rect);
				MapWindowPoints(nullptr, wnd, reinterpret_cast<POINT*>(&rect), 2);
				SetWindowPos(button, nullptr, rect.left, rect.top + delta, 0, 0, flags | SWP_NOSIZE);
			}
		}
	}
	SendMessageW(list, WM_SETREDRAW, TRUE, 0);
	RedrawWindow(list, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE);
}

static INT_PTR CALLBACK WrappedDlgProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
	switch (msg) {
	case WM_INITDIALOG:
		{
			DlgContext* ctx = (DlgContext*)lp;
			SetProp(wnd, L"DLG_CONTEXT", (HANDLE)ctx);
			ctx->hooks.AddDialogWithControls(wnd);
			EnableWindow(GetDlgItem(wnd, IDC_HISTORY), legacy_ready && history_ready);
			for (const auto& report : ctx->reports)
				SendDlgItemMessageW(wnd, IDC_PERIOD, CB_ADDSTRING, 0,
					(LPARAM)pfc::stringcvt::string_wide_from_utf8(report.period).get_ptr());
			SendDlgItemMessageW(wnd, IDC_PERIOD, CB_SETCURSEL, 0, 0);
			
			for (auto label : {L"Top 10 artists", L"Top 10 albums", L"Top 10 tracks"})
				SendDlgItemMessageW(wnd, IDC_CATEGORY, CB_ADDSTRING, 0, (LPARAM)label);
			SendDlgItemMessageW(wnd, IDC_CATEGORY, CB_SETCURSEL, 0, 0);
			HWND list = GetDlgItem(wnd, IDC_RANKINGS);
			SetWindowLongPtrW(list, GWL_EXSTYLE, GetWindowLongPtrW(list, GWL_EXSTYLE) & ~WS_EX_CLIENTEDGE);
			SetWindowPos(list, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
			const DWORD styles = LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP;
			ListView_SetExtendedListViewStyleEx(list, styles, styles);
			show_rankings(wnd, *ctx->data);
		}
		return TRUE;
		
	case WM_NOTIFY:
		{
			auto hdr = reinterpret_cast<NMHDR*>(lp);
			if (hdr->idFrom != IDC_RANKINGS || hdr->code != NM_CUSTOMDRAW) break;
			auto draw = reinterpret_cast<NMLVCUSTOMDRAW*>(lp);
			if (draw->nmcd.dwDrawStage == CDDS_PREPAINT) {
				SetWindowLongPtrW(wnd, DWLP_MSGRESULT, CDRF_NOTIFYITEMDRAW);
				return TRUE;
			}
			if (draw->nmcd.dwDrawStage == CDDS_ITEMPREPAINT &&
				!(draw->nmcd.uItemState & (CDIS_SELECTED | CDIS_HOT))) {
				auto ctx = reinterpret_cast<DlgContext*>(GetProp(wnd, L"DLG_CONTEXT"));
				if (ctx && ctx->hooks) {
					const BYTE shade = (draw->nmcd.dwItemSpec & 1) ? 30 : 35;
					draw->clrTextBk = RGB(shade, shade, shade);
				}
				SetWindowLongPtrW(wnd, DWLP_MSGRESULT, CDRF_DODEFAULT);
				return TRUE;
			}
		}
		break;

	case WM_COMMAND:
		switch (LOWORD(wp)) {
		case IDC_CATEGORY:
		case IDC_PERIOD:
			if (HIWORD(wp) == CBN_SELCHANGE) {
				auto ctx = (DlgContext*)GetProp(wnd, L"DLG_CONTEXT");
				size_t index = SendDlgItemMessageW(wnd, IDC_PERIOD, CB_GETCURSEL, 0, 0);
				if (ctx && index < ctx->reports.size()) {
					ctx->data = &ctx->reports[index];
					show_rankings(wnd, *ctx->data);
				}
			}
			return TRUE;
		case IDOK:
		case IDCANCEL:
			EndDialog(wnd, LOWORD(wp));
			break;
			
		case IDC_HISTORY:
			try { history_menu(wnd); }
			catch (const std::exception& e) { popup_message::g_show(e.what(), "Wrapped history"); }
			return TRUE;

		case IDC_COPY_CLIPBOARD:
			{
				DlgContext* ctx = (DlgContext*)GetProp(wnd, L"DLG_CONTEXT");
				if (ctx && ctx->data) copy_to_clipboard(wnd, ctx->data->text_report);
			}
			break;
			
		case IDC_VIEW_WEB:
			{
				DlgContext* ctx = (DlgContext*)GetProp(wnd, L"DLG_CONTEXT");
				if (ctx && ctx->data) generate_web_wrapped(*(ctx->data));
			}
			break;
		}
		break;
		
	case WM_DESTROY:
		{
			RemoveProp(wnd, L"DLG_CONTEXT");
		}
		break;
	}
	
	return FALSE;
}

// ============================================================================
// REPORT GENERATION
// ============================================================================

static void rank_report(wrapped_report_data_t& report_data, abort_callback& abort) {
	using totals = std::map<pfc::string8, std::pair<uint64_t, double>>;
	totals artist_stats, album_stats;
	for (const auto& rec : report_data.top_tracks) {
		abort.check();
		if (rec.play_count > 0) {
			report_data.global_time += rec.total_time;
			report_data.global_plays += rec.play_count;
			
			artist_stats[rec.artist].first += rec.play_count;
			artist_stats[rec.artist].second += rec.total_time;
			
			pfc::string8 album_key;
			album_key << rec.album_credit() << " - " << rec.album;
			album_stats[album_key].first += rec.play_count;
			album_stats[album_key].second += rec.total_time;
		}
	}

	auto sort_stats = [](const totals& src) {
		std::vector<stat_entry_t> v;
		for (auto const& [name, stats] : src) {
			v.push_back({ name, stats.first, stats.second });
		}
		std::sort(v.begin(), v.end(), [](const stat_entry_t& a, const stat_entry_t& b) {
			if (a.plays != b.plays) return a.plays > b.plays;
			return a.time > b.time;
		});
		return v;
	};

	std::sort(report_data.top_tracks.begin(), report_data.top_tracks.end(), 
		[](const wrapped_record_t& a, const wrapped_record_t& b) {
			if (a.play_count != b.play_count) return a.play_count > b.play_count;
			return a.total_time > b.total_time;
		});

	report_data.top_artists = sort_stats(artist_stats);
	report_data.top_albums = sort_stats(album_stats);

	if (report_data.top_tracks.size() > 10) report_data.top_tracks.resize(10);
}

static pfc::string8 format_text_report(const wrapped_report_data_t& data) {
	pfc::string_formatter report;
	
	report << data.period << "\r\n";
	report << "Total plays: " << data.global_plays << "\r\n";
	report << "Listening time: " << format_duration(data.global_time) << "\r\n";
	report << "\r\n";
	
	auto row = [&](size_t i, const char* name, uint64_t plays) {
		report << (i + 1) << ".  " << name << "  (" << plays << ")\r\n";
	};
	auto section = [&](const char* label, const std::vector<stat_entry_t>& entries) {
		report << label << "\r\n";
		for (size_t i = 0; i < entries.size() && i < 10; ++i)
			row(i, entries[i].name, entries[i].plays);
		report << "\r\n";
	};
	section("Top 10 Artists", data.top_artists);
	section("Top 10 Albums", data.top_albums);
	report << "Top 10 Tracks\r\n";
	for (size_t i = 0; i < data.top_tracks.size(); ++i) {
		const auto& rec = data.top_tracks[i];
		pfc::string_formatter name;
		name << rec.title << " - " << rec.artist << " [" << rec.album << "]";
		row(i, name, rec.play_count);
	}

	if (data.top_tracks.size() == 0) {
		report << "No data yet\r\n";
	}
	
	return report.c_str();
}

// ============================================================================
// MAIN MENU COMMAND
// ============================================================================

class report_task : public threaded_process_callback {
	DlgContext ctx;
	pfc::string8 error;
	bool incomplete = !legacy_ready || !history_ready;
public:
	void run(threaded_process_status&, abort_callback& abort) override {
		try {
			report_history<pfc::string8> totals;
			totals.years[local_year()];
			for (bool legacy : {true, false}) {
				if (!(legacy ? legacy_ready : history_ready)) continue;
				pfc::list_t<metadb_index_hash> hashes;
				theAPI()->get_all_hashes(legacy ? guid_wrapped_index : history_id, hashes);
				for (size_t i = 0; i < hashes.get_count(); ++i) {
					abort.check();
					history_t history;
					try { history = read_history(hashes[i], legacy); }
					catch (const exception_io&) { incomplete = true; continue; }
					for (const auto& [year, rec] : history) totals.add(year, rec);
				}
			}
			auto& all = ctx.reports.emplace_back();
			all.period = "All time";
			for (const auto& entry : totals.combined) all.top_tracks.push_back(entry.second);
			for (auto& [year, tracks] : totals.years) {
				auto& report = ctx.reports.emplace_back();
				report.period << year;
				report.top_tracks = std::move(tracks);
			}
			for (auto& report : ctx.reports) {
				rank_report(report, abort);
				report.text_report = format_text_report(report);
			}
		} catch (const exception_aborted&) { throw; }
		catch (const std::exception& e) { error = e.what(); }
	}
	void on_done(ctx_t, bool aborted) override {
		if (aborted || core_api::is_shutting_down()) return;
		if (ctx.reports.empty() && error.is_empty()) error = "Report generation failed.";
		if (!error.is_empty()) { popup_message::g_show(error, "Wrapped"); return; }
		if (incomplete) popup_message::g_show("Some history could not be loaded. Totals may be incomplete.", "Wrapped");
		ctx.data = &ctx.reports.front();
		DialogBoxParam(core_api::get_my_instance(), MAKEINTRESOURCE(IDD_WRAPPED_REPORT),
			core_api::get_main_window(), WrappedDlgProc, (LPARAM)&ctx);
	}
};

class wrapped_mainmenu : public mainmenu_commands {
public:
	t_uint32 get_command_count() override { 
		return 1; 
	}
	
	GUID get_command(t_uint32 index) override { 
		return guid_wrapped_mainmenu; 
	}
	
	void get_name(t_uint32 index, pfc::string_base& out) override { 
		out = "Wrapped Stats"; 
	}
	
	bool get_description(t_uint32 index, pfc::string_base& out) override { 
		out = "View your playback statistics summary."; 
		return true; 
	}
	
	GUID get_parent() override { 
		return mainmenu_groups::view; 
	}
	
	void execute(t_uint32 index, service_ptr_t<service_base> callback) override {
		active.flush();
		if (!threaded_process::g_run_modeless(new service_impl_t<report_task>(),
			threaded_process::flag_show_abort | threaded_process::flag_show_delayed,
			core_api::get_main_window(), "Preparing Wrapped"))
			popup_message::g_show("Could not start report generation.", "Wrapped");
	}
};

static service_factory_single_t<wrapped_mainmenu> g_wrapped_mainmenu;

}
