#pragma once
#include <cstdint>
#include <map>
#include <tuple>
#include <vector>

// Monotonic elapsed time ignores seeks and repeated pause notifications.
struct listening_timer {
	double started = 0, elapsed = 0, saved = 0;
	bool paused = true;

	void pause(double now, bool state) {
		if (paused == state) return;
		if (state) elapsed += now - started;
		else started = now;
		paused = state;
	}

	double pending(double now) const {
		return elapsed + (paused ? 0 : now - started) - saved;
	}
};

template<typename String>
struct track_record {
	uint32_t play_count = 0;
	double total_time = 0;
	uint64_t last_played = 0;
	String artist;
	String title;
	String album;
};

template<typename String>
struct report_history {
	using record = track_record<String>;
	using key = std::tuple<String, String, String>;
	std::map<key, record> combined;
	std::map<uint32_t, std::vector<record>, std::greater<uint32_t>> years;

	void add(uint32_t year, const record& rec) {
		if (!rec.play_count) return;
		if (year) years[year].push_back(rec);
		auto& total = combined[{rec.artist, rec.title, rec.album}];
		if (!total.play_count) total = rec;
		else {
			total.play_count += rec.play_count;
			total.total_time += rec.total_time;
		}
	}
};
