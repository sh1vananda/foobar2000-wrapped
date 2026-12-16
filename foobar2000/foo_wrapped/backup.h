#pragma once
#include <cstdint>
#include <cstring>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

// Both Windows targets use little-endian fixed-width fields. Preserve the
// original index keys and payloads, including records without a known year.
namespace wrapped_backup {
constexpr size_t limit = 256u * 1024 * 1024;
constexpr char magic[] = "WRAPPED1";

inline void require(bool valid) {
	if (!valid) throw std::runtime_error("Invalid, damaged or unsupported Wrapped backup.");
}

inline uint64_t checksum(std::string_view bytes) {
	uint64_t value = 14695981039346656037ULL;
	for (unsigned char c : bytes) value = (value ^ c) * 1099511628211ULL;
	return value;
}

class archive {
	std::string data = magic;
	template<typename T> void put(T value) {
		data.append(reinterpret_cast<const char*>(&value), sizeof value);
	}
public:
	void add(bool legacy, uint64_t hash, const void* bytes, size_t size) {
		if (!size || size > limit || data.size() + 13 + size + 8 > limit)
			throw std::runtime_error("Wrapped backup exceeds 256 MiB.");
		put(uint8_t(legacy));
		put(hash);
		put(uint32_t(size));
		data.append(static_cast<const char*>(bytes), size);
	}
	std::string finish() {
		put(checksum(data));
		return std::move(data);
	}
};

template<typename T> T take(std::string_view& data) {
	require(data.size() >= sizeof(T));
	T value;
	std::memcpy(&value, data.data(), sizeof value);
	data.remove_prefix(sizeof value);
	return value;
}

template<typename Visitor> void visit(std::string_view data, Visitor visitor) {
	require(data.size() >= 16 && data.size() <= limit && data.substr(0, 8) == magic);
	auto tail = data.substr(data.size() - 8);
	data.remove_suffix(8);
	require(checksum(data) == take<uint64_t>(tail));
	data.remove_prefix(8);
	std::set<std::pair<bool, uint64_t>> seen;
	while (!data.empty()) {
		const auto legacy = take<uint8_t>(data);
		const auto hash = take<uint64_t>(data);
		const auto length = take<uint32_t>(data);
		require(legacy <= 1 && length && length <= data.size() && seen.emplace(legacy != 0, hash).second);
		visitor(legacy != 0, hash, data.substr(0, length));
		data.remove_prefix(length);
	}
}
}
