#include "listening.h"
#include <cassert>
#include <string>

int main() {
	listening_timer timer;
	timer.pause(5, false);
	timer.pause(15, true);
	timer.pause(25, true);
	assert(timer.pending(100) == 10);
	timer.pause(100, false);
	timer.saved += timer.pending(150);
	assert(timer.saved == 60);
	assert(timer.pending(150) == 0);
	timer.pause(165, true);
	assert(timer.pending(300) == 15);

	report_history<std::string> history;
	track_record<std::string> track{2, 200, 0, "Artist", "Song", "Album"};
	history.add(0, track);
	assert(history.years.empty());
	track.play_count = 1;
	track.total_time = 75;
	history.add(2025, track);
	history.add(2026, track);
	track.album = "Live";
	history.add(2026, track);
	assert(history.combined.size() == 2);
	const auto& total = history.combined.at({"Artist", "Song", "Album"});
	assert(total.play_count == 4 && total.total_time == 350);
	assert(history.years.at(2025).size() == 1);
	assert(history.years.at(2026).size() == 2);
	assert(history.years.at(2026).front().play_count == 1);
}
