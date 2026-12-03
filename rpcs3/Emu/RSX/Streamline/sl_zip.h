#pragma once

#include "util/types.hpp"

#include <span>
#include <string>
#include <vector>

// Minimal in-memory ZIP reader (stored and deflate, ZIP64 aware) for the Streamline release archive.
// Only used after the archive's SHA-256 matched the pinned value, but still written defensively.
namespace nvidia_sl::zip
{
	struct entry
	{
		std::string name;
		u16 flags = 0;
		u16 method = 0;
		u32 crc32 = 0;
		u64 compressed_size = 0;
		u64 size = 0;
		u64 local_header_offset = 0;
	};

	bool read_directory(std::span<const u8> data, std::vector<entry>& entries, std::string& error);

	// Extracts one entry into out. Fails if the entry is encrypted, uses another method, is larger than
	// max_size, or its size or CRC-32 does not match the directory.
	bool extract(std::span<const u8> data, const entry& e, std::vector<u8>& out, u64 max_size, std::string& error);
}
