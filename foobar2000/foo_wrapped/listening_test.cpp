#include "listening.h"
#include "backup.h"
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
	track_record<std::string> track{2, 200, 0, "Artist", "Song", "Album", ""};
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

	assert(late_repeat(28, 0.01, 30));
	assert(!late_repeat(2, 0.01, 30));
	assert(!late_repeat(28, 11, 30));
	assert(!late_repeat(60, 60, 300));
	assert(late_repeat(60, 0, 0));

	assert(track.album_credit() == track.artist);
	track.album_artist = "Various Artists";
	history.add(2027, track);
	assert(history.combined.at({"Artist", "Song", "Live"}).album_credit() == "Various Artists");
	auto second = track;
	second.artist = "Another Artist";
	assert(second.album_credit() == track.album_credit());

	std::map<int, int> local{{2026, 42}}, backup{{2025, 11}, {2026, 10}};
	assert(restore_missing(local, backup));
	assert(local.at(2026) == 42 && local.at(2025) == 11);
	assert(!restore_missing(local, backup));

	wrapped_backup::archive archive;
	archive.add(true, 33, "old", 3);
	archive.add(false, 33, "a\0b", 3);
	auto bytes = archive.finish();
	int seen = 0;
	wrapped_backup::visit(bytes, [&](bool legacy, uint64_t hash, std::string_view data) {
		assert(hash == 33);
		assert(data == (legacy ? std::string_view("old") : std::string_view("a\0b", 3)));
		++seen;
	});
	assert(seen == 2);
	auto rejected = [](std::string_view data) {
		try { wrapped_backup::visit(data, [](bool, uint64_t, std::string_view) {}); }
		catch (const std::runtime_error&) { return true; }
		return false;
	};
	for (size_t n = 0; n < bytes.size(); ++n)
		assert(rejected(std::string_view(bytes).substr(0, n)));
	bytes[22] ^= 1;
	assert(rejected(bytes));
	wrapped_backup::archive duplicates;
	duplicates.add(false, 33, "a", 1);
	duplicates.add(false, 33, "b", 1);
	assert(rejected(duplicates.finish()));
}
