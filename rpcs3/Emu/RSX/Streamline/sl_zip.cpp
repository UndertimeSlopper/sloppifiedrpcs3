#include "stdafx.h"
#include "sl_zip.h"

#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <limits>

namespace nvidia_sl::zip
{
	namespace
	{
		constexpr u32 sig_local = 0x04034b50;
		constexpr u32 sig_central = 0x02014b50;
		constexpr u32 sig_eocd = 0x06054b50;
		constexpr u32 sig_eocd64 = 0x06064b50;
		constexpr u32 sig_eocd64_locator = 0x07064b50;

		struct reader
		{
			std::span<const u8> data;
			u64 pos = 0;
			bool ok = true;

			bool has(u64 n) const
			{
				return ok && pos <= data.size() && n <= data.size() - pos;
			}

			template <typename T>
			T get()
			{
				if (!has(sizeof(T)))
				{
					ok = false;
					return T{};
				}

				T v{};
				for (usz i = 0; i < sizeof(T); i++)
				{
					v |= static_cast<T>(static_cast<T>(data[pos + i]) << (8 * i));
				}

				pos += sizeof(T);
				return v;
			}

			std::span<const u8> bytes(u64 n)
			{
				if (!has(n))
				{
					ok = false;
					return {};
				}

				const auto r = data.subspan(static_cast<usz>(pos), static_cast<usz>(n));
				pos += n;
				return r;
			}
		};

		u32 read_u32_at(std::span<const u8> data, u64 off)
		{
			reader r{data, off};
			const u32 v = r.get<u32>();
			return r.ok ? v : 0;
		}
	}

	bool read_directory(std::span<const u8> data, std::vector<entry>& entries, std::string& error)
	{
		entries.clear();

		if (data.size() < 22)
		{
			error = "Archive is too small";
			return false;
		}

		// Locate the end of central directory record (followed by at most 65535 bytes of comment)
		u64 eocd = umax;
		const u64 last = data.size() - 22;
		const u64 first = last > 0xffff ? last - 0xffff : 0;

		for (u64 off = last + 1; off-- > first;)
		{
			if (read_u32_at(data, off) == sig_eocd)
			{
				eocd = off;
				break;
			}
		}

		if (eocd == umax)
		{
			error = "End of central directory not found";
			return false;
		}

		reader r{data, eocd + 4};
		const u16 disk = r.get<u16>();
		const u16 cd_disk = r.get<u16>();
		const u16 entries_disk = r.get<u16>();
		u64 entry_count = r.get<u16>();
		u64 cd_size = r.get<u32>();
		u64 cd_offset = r.get<u32>();

		if (!r.ok || disk != 0 || cd_disk != 0 || entries_disk != entry_count)
		{
			error = "Multi-part archives are not supported";
			return false;
		}

		if (entry_count == 0xffff || cd_size == 0xffffffff || cd_offset == 0xffffffff)
		{
			// ZIP64: the locator sits right before the EOCD record
			if (eocd < 20 || read_u32_at(data, eocd - 20) != sig_eocd64_locator)
			{
				error = "ZIP64 locator not found";
				return false;
			}

			reader loc{data, eocd - 20 + 4};
			loc.get<u32>(); // disk with the ZIP64 EOCD
			const u64 eocd64 = loc.get<u64>();

			reader z{data, eocd64};
			if (!loc.ok || z.get<u32>() != sig_eocd64)
			{
				error = "ZIP64 end of central directory not found";
				return false;
			}

			z.get<u64>(); // record size
			z.get<u16>(); // version made by
			z.get<u16>(); // version needed
			const u32 disk64 = z.get<u32>();
			const u32 cd_disk64 = z.get<u32>();
			const u64 entries_disk64 = z.get<u64>();
			entry_count = z.get<u64>();
			cd_size = z.get<u64>();
			cd_offset = z.get<u64>();

			if (!z.ok || disk64 != 0 || cd_disk64 != 0 || entries_disk64 != entry_count)
			{
				error = "Invalid ZIP64 end of central directory";
				return false;
			}
		}

		if (cd_offset > data.size() || cd_size > data.size() - cd_offset || entry_count > cd_size / 46)
		{
			error = "Central directory out of bounds";
			return false;
		}

		entries.reserve(static_cast<usz>(entry_count));
		reader cd{data.first(static_cast<usz>(cd_offset + cd_size)), cd_offset};

		for (u64 i = 0; i < entry_count; i++)
		{
			if (cd.get<u32>() != sig_central)
			{
				error = "Invalid central directory entry";
				return false;
			}

			entry e;
			cd.get<u16>(); // version made by
			cd.get<u16>(); // version needed
			e.flags = cd.get<u16>();
			e.method = cd.get<u16>();
			cd.get<u16>(); // time
			cd.get<u16>(); // date
			e.crc32 = cd.get<u32>();
			e.compressed_size = cd.get<u32>();
			e.size = cd.get<u32>();
			const u16 name_len = cd.get<u16>();
			const u16 extra_len = cd.get<u16>();
			const u16 comment_len = cd.get<u16>();
			const u16 disk_start = cd.get<u16>();
			cd.get<u16>(); // internal attributes
			cd.get<u32>(); // external attributes
			e.local_header_offset = cd.get<u32>();

			const auto name = cd.bytes(name_len);
			const auto extra = cd.bytes(extra_len);
			cd.bytes(comment_len);

			if (!cd.ok)
			{
				error = "Truncated central directory";
				return false;
			}

			if (disk_start != 0 && disk_start != 0xffff)
			{
				error = "Multi-part archives are not supported";
				return false;
			}

			e.name.assign(reinterpret_cast<const char*>(name.data()), name.size());

			// ZIP64 extended information: present fields replace the 32-bit values that are 0xffffffff, in this order
			for (reader x{extra}; x.has(4);)
			{
				const u16 id = x.get<u16>();
				const u16 len = x.get<u16>();
				const auto field = x.bytes(len);

				if (!x.ok || id != 0x0001)
				{
					continue;
				}

				reader f{field};
				if (e.size == 0xffffffff) e.size = f.get<u64>();
				if (e.compressed_size == 0xffffffff) e.compressed_size = f.get<u64>();
				if (e.local_header_offset == 0xffffffff) e.local_header_offset = f.get<u64>();

				if (!f.ok)
				{
					error = "Invalid ZIP64 extra field";
					return false;
				}
			}

			entries.push_back(std::move(e));
		}

		return true;
	}

	bool extract(std::span<const u8> data, const entry& e, std::vector<u8>& out, u64 max_size, std::string& error)
	{
		out.clear();

		if (e.flags & 1)
		{
			error = "Encrypted entry: " + e.name;
			return false;
		}

		if (e.method != 0 && e.method != 8)
		{
			error = "Unsupported compression method in " + e.name;
			return false;
		}

		if (e.size > max_size || e.size > std::numeric_limits<usz>::max())
		{
			error = "Entry too large: " + e.name;
			return false;
		}

		reader lh{data, e.local_header_offset};
		if (lh.get<u32>() != sig_local)
		{
			error = "Invalid local header for " + e.name;
			return false;
		}

		lh.bytes(22); // version, flags, method, time, date, crc, sizes (taken from the central directory)
		const u16 name_len = lh.get<u16>();
		const u16 extra_len = lh.get<u16>();
		lh.bytes(name_len);
		lh.bytes(extra_len);
		const auto packed = lh.bytes(e.compressed_size);

		if (!lh.ok)
		{
			error = "Entry data out of bounds: " + e.name;
			return false;
		}

		if (e.method == 0)
		{
			if (e.compressed_size != e.size)
			{
				error = "Size mismatch in stored entry " + e.name;
				return false;
			}

			out.assign(packed.begin(), packed.end());
		}
		else
		{
			out.resize(static_cast<usz>(e.size));

			z_stream zs{};
			if (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
			{
				error = "inflateInit2 failed";
				return false;
			}

			usz in_pos = 0;
			usz out_pos = 0;
			int res = Z_OK;
			u8 dummy = 0; // zlib rejects a null output pointer, which an empty vector has

			while (res == Z_OK)
			{
				constexpr usz chunk = 1u << 30;
				const usz in_left = packed.size() - in_pos;
				const usz out_left = out.size() - out_pos;

				zs.next_in = reinterpret_cast<decltype(zs.next_in)>(const_cast<u8*>(packed.data() + in_pos));
				zs.avail_in = static_cast<uInt>(std::min(in_left, chunk));
				zs.next_out = out.empty() ? &dummy : out.data() + out_pos;
				zs.avail_out = static_cast<uInt>(std::min(out_left, chunk));

				const uInt in_before = zs.avail_in;
				const uInt out_before = zs.avail_out;

				res = inflate(&zs, Z_NO_FLUSH);

				in_pos += in_before - zs.avail_in;
				out_pos += out_before - zs.avail_out;

				if (res == Z_OK && in_before == zs.avail_in && out_before == zs.avail_out)
				{
					// No progress: input exhausted or output full before the end of the stream
					res = Z_DATA_ERROR;
				}
			}

			inflateEnd(&zs);

			if (res != Z_STREAM_END || out_pos != out.size())
			{
				out.clear();
				error = "Decompression failed for " + e.name;
				return false;
			}
		}

		uLong crc = crc32(0L, Z_NULL, 0);
		for (usz pos = 0; pos < out.size();)
		{
			const usz n = std::min<usz>(out.size() - pos, 1u << 30);
			crc = crc32(crc, out.data() + pos, static_cast<uInt>(n));
			pos += n;
		}

		if (static_cast<u32>(crc) != e.crc32)
		{
			out.clear();
			error = "CRC mismatch in " + e.name;
			return false;
		}

		return true;
	}
}
