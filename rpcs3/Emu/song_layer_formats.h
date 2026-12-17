#pragma once

// Song layer file formats with no emulator dependencies, so they can be tested on their own:
// - reading files out of an Xbox 360 STFS package (the CON / LIVE files Rock Band customs ship in)
// - splitting and editing Rock Band DTA text
// - building MOGGs: Ogg/Vorbis parsing, exact granules, the seek map, 0x0B counter-mode encryption (the
//   AES block function is passed in)
// - an empty lipsync milo

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace song_layer::formats
{
	struct stfs_entry
	{
		std::string path;        // full path inside the package, '/'-separated
		bool is_directory = false;
		bool consecutive = false; // the blocks follow each other; otherwise follow the hash-table chain
		std::uint32_t blocks = 0;
		std::uint32_t start = 0;  // first data block number
		std::uint64_t size = 0;
	};

	// Reads an STFS package through a read callback (offset, destination, size -> success), so only the
	// blocks that are needed are read. Supports the single-hash-table layout (bit 0 of the volume
	// descriptor's block separation byte set), which every Rock Band package checked so far uses.
	class stfs_reader
	{
	public:
		using read_fn = std::function<bool(std::uint64_t offset, void* dst, std::size_t size)>;

		bool open(read_fn read)
		{
			m_read = std::move(read);
			m_entries.clear();
			m_l0_table_index = ~0ull;

			std::array<std::uint8_t, 0x3A0> header{};

			if (!m_read(0, header.data(), header.size()))
			{
				return fail("cannot read the header");
			}

			if (std::memcmp(header.data(), "CON ", 4) != 0 && std::memcmp(header.data(), "LIVE", 4) != 0 && std::memcmp(header.data(), "PIRS", 4) != 0)
			{
				return fail("not an STFS package");
			}

			if (!(header[0x37B] & 1))
			{
				return fail("two-table STFS layout (not supported)");
			}

			const std::uint32_t header_size = be32(header.data() + 0x340);
			m_base = ((static_cast<std::uint64_t>(header_size) + 0xFFF) & ~0xFFFull) + 0x1000;

			const std::uint32_t table_blocks = header[0x37C] | (header[0x37D] << 8);
			const std::uint32_t table_start = le24(header.data() + 0x37E);

			if (table_blocks == 0 || table_blocks > 0x400)
			{
				return fail("implausible file table size");
			}

			std::vector<std::uint32_t> chain;

			if (!block_chain(table_start, table_blocks, false, chain))
			{
				return fail("cannot follow the file table's blocks");
			}

			// Raw entries by table position: parent indices refer to positions, empty slots included
			struct raw_entry
			{
				std::string name;
				std::int16_t parent;
				stfs_entry entry;
			};

			std::vector<raw_entry> raw;
			std::array<std::uint8_t, 0x1000> block{};

			for (const std::uint32_t b : chain)
			{
				if (!m_read(block_offset(b), block.data(), block.size()))
				{
					return fail("cannot read the file table");
				}

				for (std::size_t e = 0; e < block.size(); e += 0x40)
				{
					const std::uint8_t* p = block.data() + e;
					raw_entry r{};
					const std::size_t name_length = p[0x28] & 0x3F;
					r.name.assign(reinterpret_cast<const char*>(p), name_length);
					r.parent = static_cast<std::int16_t>((p[0x32] << 8) | p[0x33]);
					r.entry.is_directory = (p[0x28] & 0x80) != 0;
					r.entry.consecutive = (p[0x28] & 0x40) != 0;
					r.entry.blocks = le24(p + 0x29);
					r.entry.start = le24(p + 0x2F);
					r.entry.size = be32(p + 0x34);
					raw.push_back(std::move(r));
				}
			}

			for (std::size_t i = 0; i < raw.size(); i++)
			{
				if (raw[i].name.empty())
				{
					continue;
				}

				std::string path = raw[i].name;
				std::int32_t parent = raw[i].parent;

				for (std::size_t depth = 0; parent != -1; depth++)
				{
					if (parent < 0 || static_cast<std::size_t>(parent) >= raw.size() || raw[parent].name.empty() || depth > 32)
					{
						return fail("broken directory structure");
					}

					path = raw[parent].name + "/" + path;
					parent = raw[parent].parent;
				}

				stfs_entry entry = raw[i].entry;
				entry.path = std::move(path);
				m_entries.push_back(std::move(entry));
			}

			return true;
		}

		const std::vector<stfs_entry>& entries() const
		{
			return m_entries;
		}

		// Finds a file by path, ignoring case
		const stfs_entry* find(std::string_view path) const
		{
			for (const stfs_entry& entry : m_entries)
			{
				if (!entry.is_directory && iequals(entry.path, path))
				{
					return &entry;
				}
			}

			return nullptr;
		}

		// Reads up to max_size bytes of a file
		bool read(const stfs_entry& entry, std::vector<std::uint8_t>& out, std::uint64_t max_size = ~0ull)
		{
			const std::uint64_t size = std::min(entry.size, max_size);

			if (entry.is_directory || entry.size > static_cast<std::uint64_t>(entry.blocks) * 0x1000)
			{
				return fail("bad file entry");
			}

			const std::uint32_t needed = static_cast<std::uint32_t>((size + 0xFFF) / 0x1000);
			std::vector<std::uint32_t> chain;

			if (!block_chain(entry.start, needed, entry.consecutive, chain))
			{
				return fail("cannot follow the file's blocks");
			}

			out.resize(size);
			std::size_t i = 0;

			// Read runs of blocks that are next to each other in the package in one go
			while (i < chain.size())
			{
				const std::uint64_t offset = block_offset(chain[i]);
				std::size_t run = 1;

				while (i + run < chain.size() && block_offset(chain[i + run]) == offset + run * 0x1000)
				{
					run++;
				}

				const std::uint64_t from = static_cast<std::uint64_t>(i) * 0x1000;
				const std::size_t length = static_cast<std::size_t>(std::min<std::uint64_t>(run * 0x1000, size - from));

				if (!m_read(offset, out.data() + from, length))
				{
					return fail("cannot read file data");
				}

				i += run;
			}

			return true;
		}

		const std::string& error() const
		{
			return m_error;
		}

	private:
		static std::uint32_t be32(const std::uint8_t* p)
		{
			return (static_cast<std::uint32_t>(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
		}

		static std::uint32_t le24(const std::uint8_t* p)
		{
			return p[0] | (p[1] << 8) | (p[2] << 16);
		}

		static bool iequals(std::string_view a, std::string_view b)
		{
			if (a.size() != b.size())
			{
				return false;
			}

			for (std::size_t i = 0; i < a.size(); i++)
			{
				const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };

				if (lower(a[i]) != lower(b[i]))
				{
					return false;
				}
			}

			return true;
		}

		bool fail(std::string message)
		{
			m_error = std::move(message);
			return false;
		}

		// Package offset of data block n: a level-0 hash table precedes every 0xAA data blocks, a
		// level-1 table every 0xAA * 0xAA (one table per level in this layout)
		std::uint64_t block_offset(std::uint32_t n) const
		{
			std::uint64_t adjust = 0;

			if (n >= 0xAA)
			{
				adjust += n / 0xAA + 1;
			}

			if (n >= 0x70E4)
			{
				adjust += n / 0x70E4 + 1;
			}

			return m_base + ((n + adjust) << 12);
		}

		// The next block of a non-consecutive file, from block n's level-0 hash entry
		// (0x18 bytes: SHA-1, status byte, 24-bit big-endian next block)
		bool next_block(std::uint32_t n, std::uint32_t& next)
		{
			const std::uint64_t table = n / 0xAA;

			if (table != m_l0_table_index)
			{
				if (!m_read(block_offset(static_cast<std::uint32_t>(table * 0xAA)) - 0x1000, m_l0_table.data(), m_l0_table.size()))
				{
					return false;
				}

				m_l0_table_index = table;
			}

			const std::uint8_t* entry = m_l0_table.data() + (n % 0xAA) * 0x18;
			next = (entry[0x15] << 16) | (entry[0x16] << 8) | entry[0x17];
			return true;
		}

		bool block_chain(std::uint32_t start, std::uint32_t count, bool consecutive, std::vector<std::uint32_t>& chain)
		{
			chain.clear();
			chain.reserve(count);
			std::uint32_t n = start;

			for (std::uint32_t i = 0; i < count; i++)
			{
				if (n >= 0xFFFFFF)
				{
					return false;
				}

				chain.push_back(n);

				if (i + 1 < count)
				{
					if (consecutive)
					{
						n++;
					}
					else if (!next_block(n, n))
					{
						return false;
					}
				}
			}

			return true;
		}

		read_fn m_read;
		std::uint64_t m_base = 0;
		std::vector<stfs_entry> m_entries;
		std::array<std::uint8_t, 0x1000> m_l0_table{};
		std::uint64_t m_l0_table_index = ~0ull;
		std::string m_error;
	};

	// Splits DTA text into its top-level parenthesised entries ("strings", 'symbols' and ; comments are
	// skipped over). Returns nothing if the parentheses do not balance.
	inline std::vector<std::string_view> split_dta(std::string_view text)
	{
		std::vector<std::string_view> entries;
		std::size_t depth = 0;
		std::size_t start = 0;

		for (std::size_t i = 0; i < text.size(); i++)
		{
			const char c = text[i];

			if (c == '"' || c == '\'')
			{
				const std::size_t end = text.find(c, i + 1);

				if (end == std::string_view::npos)
				{
					return {};
				}

				i = end;
			}
			else if (c == ';')
			{
				const std::size_t end = text.find('\n', i);
				i = end == std::string_view::npos ? text.size() : end;
			}
			else if (c == '(')
			{
				if (depth++ == 0)
				{
					start = i;
				}
			}
			else if (c == ')')
			{
				if (depth == 0)
				{
					return {};
				}

				if (--depth == 0)
				{
					entries.push_back(text.substr(start, i - start + 1));
				}
			}
		}

		return depth == 0 ? entries : std::vector<std::string_view>{};
	}

	// The song folder an entry's audio path names: "songs/<folder>/<folder>" -> <folder>. The path may be a
	// "string" or a 'symbol': Onyx-written songs.dta files (seen in community PS3 packages) use
	// ('name' 'songs/x/x')
	inline std::string dta_song_folder(std::string_view entry)
	{
		const std::size_t at = std::min(entry.find("\"songs/"), entry.find("'songs/"));

		if (at == std::string_view::npos)
		{
			return {};
		}

		const std::size_t from = at + 7;
		const std::size_t end = entry.find_first_of("/\"'", from);

		if (end == std::string_view::npos || entry[end] != '/')
		{
			return {};
		}

		return std::string(entry.substr(from, end - from));
	}

	// The key of a songs.dta entry, (key ...): written bare, as a 'symbol' or as a "string"
	inline std::string dta_entry_key(std::string_view entry)
	{
		std::size_t at = entry.find('(');

		if (at == std::string_view::npos || (at = entry.find_first_not_of(" \t\r\n", at + 1)) == std::string_view::npos)
		{
			return {};
		}

		if (entry[at] == '\'' || entry[at] == '"')
		{
			const std::size_t end = entry.find(entry[at], at + 1);
			return end == std::string_view::npos ? std::string() : std::string(entry.substr(at + 1, end - at - 1));
		}

		const std::size_t end = entry.find_first_of(" \t\r\n()", at);
		return std::string(entry.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at));
	}

	struct dta_value
	{
		std::size_t begin; // value position in the entry
		std::size_t end;
	};

	// Finds every "(key value)" pair (the key optionally 'quoted') outside strings and comments
	inline std::vector<dta_value> find_dta_values(std::string_view entry, std::string_view key)
	{
		std::vector<dta_value> found;

		const auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };

		for (std::size_t i = 0; i < entry.size(); i++)
		{
			const char c = entry[i];

			if (c == '"')
			{
				const std::size_t end = entry.find('"', i + 1);
				i = end == std::string_view::npos ? entry.size() : end;
				continue;
			}

			if (c == ';')
			{
				const std::size_t end = entry.find('\n', i);
				i = end == std::string_view::npos ? entry.size() : end;
				continue;
			}

			if (c != '(')
			{
				continue;
			}

			std::size_t p = i + 1;

			while (p < entry.size() && is_space(entry[p]))
			{
				p++;
			}

			const bool quoted = p < entry.size() && entry[p] == '\'';
			p += quoted ? 1 : 0;

			if (entry.substr(p, key.size()) != key)
			{
				continue;
			}

			p += key.size();

			if (quoted)
			{
				if (p >= entry.size() || entry[p] != '\'')
				{
					continue;
				}

				p++;
			}

			if (p >= entry.size() || !is_space(entry[p]))
			{
				continue;
			}

			while (p < entry.size() && is_space(entry[p]))
			{
				p++;
			}

			std::size_t end = p;

			while (end < entry.size() && !is_space(entry[end]) && entry[end] != ')' && entry[end] != '(')
			{
				end++;
			}

			std::size_t close = end;

			while (close < entry.size() && is_space(entry[close]))
			{
				close++;
			}

			if (end > p && close < entry.size() && entry[close] == ')')
			{
				found.push_back({p, end});
			}
		}

		return found;
	}

	// Replaces the value of every "(key value)" pair that change() returns a new value for
	inline std::string edit_dta_values(std::string entry, std::string_view key, const std::function<std::string(std::string_view)>& change)
	{
		const std::vector<dta_value> values = find_dta_values(entry, key);

		for (auto it = values.rbegin(); it != values.rend(); ++it)
		{
			const std::string replacement = change(std::string_view(entry).substr(it->begin, it->end - it->begin));

			if (!replacement.empty())
			{
				entry.replace(it->begin, it->end - it->begin, replacement);
			}
		}

		return entry;
	}

	// ---- MOGG (Rock Band's multichannel Ogg Vorbis container) ----

	// One seek-table entry per 20000 samples, at 0x8000-byte steps through the Ogg data
	constexpr std::uint32_t mogg_chunk_size = 20000;
	constexpr std::uint32_t mogg_seek_increment = 0x8000;

	// Version 0x0B MOGG: AES-128 in counter mode over the Ogg data, with this public key (Onyx,
	// onyx-moggcrypt/cbits/keys.h ctrKey0B)
	constexpr std::array<std::uint8_t, 16> mogg_0b_key{0x37, 0xB2, 0xE2, 0xB9, 0x1C, 0x74, 0xFA, 0x9E, 0x38, 0x81, 0x08, 0xEA, 0x36, 0x23, 0xDB, 0xE4};

	inline std::uint32_t get_le32(const std::uint8_t* p)
	{
		return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
	}

	inline std::uint64_t get_le64(const std::uint8_t* p)
	{
		return get_le32(p) | (static_cast<std::uint64_t>(get_le32(p + 4)) << 32);
	}

	inline void put_le32(std::uint8_t* p, std::uint32_t v)
	{
		for (int i = 0; i < 4; i++)
		{
			p[i] = static_cast<std::uint8_t>(v >> (8 * i));
		}
	}

	inline void put_le64(std::uint8_t* p, std::uint64_t v)
	{
		put_le32(p, static_cast<std::uint32_t>(v));
		put_le32(p + 4, static_cast<std::uint32_t>(v >> 32));
	}

	// Ogg page checksum: CRC-32 with polynomial 0x04C11DB7, MSB first, no reflection, initial value 0,
	// over the page with its checksum field zeroed (RFC 3533)
	inline std::uint32_t ogg_crc(std::uint32_t crc, const std::uint8_t* data, std::size_t size)
	{
		static const std::array<std::uint32_t, 256> table = []
		{
			std::array<std::uint32_t, 256> t{};

			for (std::uint32_t i = 0; i < 256; i++)
			{
				std::uint32_t r = i << 24;

				for (int k = 0; k < 8; k++)
				{
					r = (r & 0x80000000u) ? (r << 1) ^ 0x04C11DB7u : (r << 1);
				}

				t[i] = r;
			}

			return t;
		}();

		for (std::size_t i = 0; i < size; i++)
		{
			crc = (crc << 8) ^ table[((crc >> 24) ^ data[i]) & 0xFF];
		}

		return crc;
	}

	inline std::uint32_t ogg_page_crc(const std::uint8_t* page, std::size_t size)
	{
		std::uint8_t header[27];
		std::memcpy(header, page, 27);
		std::memset(header + 22, 0, 4);
		return ogg_crc(ogg_crc(0, header, 27), page + 27, size - 27);
	}

	struct ogg_page_ref
	{
		std::size_t offset = 0;        // in the Ogg data
		std::size_t size = 0;          // header and body
		std::int64_t granule = -1;     // as stored
		std::int64_t last_packet = -1; // the last packet that ends on this page, -1 if none does
	};

	// The pages and packets of a single Vorbis stream. Each audio packet's block size comes from its mode
	// (setup header) and the two block sizes (identification header); a decoder outputs (previous block +
	// this block) / 4 samples per packet after the first. end_sample[k] is the number of samples a
	// decoder has output once it has decoded packet k, counting from the start of the stream.
	struct vorbis_layout
	{
		std::vector<ogg_page_ref> pages;
		std::vector<std::uint32_t> block_size; // per packet; 0 for the three header packets
		std::vector<std::uint64_t> end_sample; // per packet; 0 for the header packets
		std::uint32_t channels = 0;
		std::uint32_t sample_rate = 0;
		std::string error;
	};

	namespace detail
	{
		// The block flag of each mode, read from the end of the setup header: the mode table is its last
		// section, and each mode is 41 bits (block flag, 16-bit window type 0, 16-bit transform type 0,
		// 8-bit mapping), preceded by a 6-bit count. The same backwards search as ffmpeg's vorbis_parser.
		inline std::vector<bool> vorbis_mode_block_flags(const std::vector<std::uint8_t>& setup)
		{
			std::size_t last = setup.size();

			while (last > 0 && setup[last - 1] == 0)
			{
				last--;
			}

			if (last == 0)
			{
				return {};
			}

			int top = 7;

			while (!((setup[last - 1] >> top) & 1))
			{
				top--;
			}

			const std::int64_t framing = static_cast<std::int64_t>(last - 1) * 8 + top;

			const auto bit = [&](std::int64_t i) -> std::uint32_t
			{
				return (setup[static_cast<std::size_t>(i >> 3)] >> (i & 7)) & 1;
			};

			const auto field = [&](std::int64_t i, int n) -> std::uint32_t
			{
				std::uint32_t v = 0;

				for (int k = 0; k < n; k++)
				{
					v |= bit(i + k) << k;
				}

				return v;
			};

			std::int64_t modes = 0;

			for (std::int64_t n = 1; n <= 64; n++)
			{
				const std::int64_t start = framing - 41 * n;

				if (start - 6 < 7 * 8 || field(start + 1, 16) != 0 || field(start + 17, 16) != 0)
				{
					break;
				}

				if (field(start - 6, 6) + 1 == n)
				{
					modes = n;
				}
			}

			std::vector<bool> flags;

			for (std::int64_t k = modes; k > 0; k--)
			{
				flags.push_back(bit(framing - 41 * k) != 0);
			}

			return flags;
		}
	}

	inline vorbis_layout parse_vorbis(const std::vector<std::uint8_t>& ogg)
	{
		vorbis_layout out;
		std::vector<std::uint8_t> packet; // whole for the header packets; only the first byte after them
		std::size_t packet_size = 0;
		bool in_packet = false;
		std::uint32_t serial = 0;
		std::uint32_t block_sizes[2]{};
		std::vector<bool> block_flags;
		std::uint32_t mode_bits = 0;
		std::uint64_t position = 0;
		std::size_t pos = 0;

		const auto fail = [&](std::string why)
		{
			out.error = std::move(why) + " (at byte " + std::to_string(pos) + ")";
			return std::move(out);
		};

		while (pos < ogg.size())
		{
			if (pos + 27 > ogg.size() || std::memcmp(ogg.data() + pos, "OggS", 4) != 0 || ogg[pos + 4] != 0)
			{
				return fail("not an Ogg page");
			}

			const std::uint8_t flags = ogg[pos + 5];
			const std::uint8_t segments = ogg[pos + 26];

			if (pos + 27 + segments > ogg.size())
			{
				return fail("truncated page");
			}

			std::size_t body = 0;

			for (std::uint32_t i = 0; i < segments; i++)
			{
				body += ogg[pos + 27 + i];
			}

			const std::size_t page_size = 27 + segments + body;

			if (pos + page_size > ogg.size())
			{
				return fail("truncated page");
			}

			if (ogg_page_crc(ogg.data() + pos, page_size) != get_le32(ogg.data() + pos + 22))
			{
				return fail("page checksum mismatch");
			}

			if (out.pages.empty())
			{
				serial = get_le32(ogg.data() + pos + 14);
			}
			else if (get_le32(ogg.data() + pos + 14) != serial)
			{
				return fail("more than one logical stream");
			}

			if (((flags & 1) != 0) != in_packet)
			{
				return fail("packet continuation mismatch");
			}

			ogg_page_ref page;
			page.offset = pos;
			page.size = page_size;
			page.granule = static_cast<std::int64_t>(get_le64(ogg.data() + pos + 6));

			std::size_t data = pos + 27 + segments;

			for (std::uint32_t i = 0; i < segments; i++)
			{
				const std::uint8_t lace = ogg[pos + 27 + i];
				const std::size_t index = out.block_size.size();

				if (index < 3)
				{
					packet.insert(packet.end(), ogg.begin() + data, ogg.begin() + data + lace);
				}
				else if (packet.empty() && lace)
				{
					packet.push_back(ogg[data]);
				}

				packet_size += lace;
				data += lace;
				in_packet = true;

				if (lace == 255)
				{
					continue;
				}

				// A packet ends here
				if (index == 0)
				{
					if (packet.size() < 30 || packet[0] != 1 || std::memcmp(packet.data() + 1, "vorbis", 6) != 0)
					{
						return fail("no Vorbis identification header");
					}

					out.channels = packet[11];
					out.sample_rate = get_le32(packet.data() + 12);
					block_sizes[0] = 1u << (packet[28] & 0xF);
					block_sizes[1] = 1u << (packet[28] >> 4);

					if (block_sizes[0] < 64 || block_sizes[0] > block_sizes[1] || block_sizes[1] > 8192)
					{
						return fail("bad Vorbis block sizes");
					}
				}
				else if (index == 1)
				{
					if (packet.size() < 7 || packet[0] != 3 || std::memcmp(packet.data() + 1, "vorbis", 6) != 0)
					{
						return fail("no Vorbis comment header");
					}
				}
				else if (index == 2)
				{
					if (packet.size() < 7 || packet[0] != 5 || std::memcmp(packet.data() + 1, "vorbis", 6) != 0)
					{
						return fail("no Vorbis setup header");
					}

					block_flags = detail::vorbis_mode_block_flags(packet);

					if (block_flags.empty())
					{
						return fail("Vorbis mode table not found");
					}

					while ((std::size_t{1} << mode_bits) < block_flags.size())
					{
						mode_bits++;
					}
				}

				std::uint32_t size = 0;

				if (index >= 3)
				{
					if (packet_size == 0 || (packet[0] & 1) != 0)
					{
						return fail("not a Vorbis audio packet");
					}

					const std::uint32_t mode = (packet[0] >> 1) & ((1u << mode_bits) - 1);

					if (mode >= block_flags.size())
					{
						return fail("Vorbis packet with an unknown mode");
					}

					size = block_sizes[block_flags[mode] ? 1 : 0];

					if (index > 3)
					{
						position += out.block_size.back() / 4 + size / 4;
					}
				}

				out.block_size.push_back(size);
				out.end_sample.push_back(position);
				page.last_packet = static_cast<std::int64_t>(index);
				packet.clear();
				packet_size = 0;
				in_packet = false;
			}

			out.pages.push_back(page);
			pos += page_size;
		}

		if (out.block_size.size() < 4)
		{
			return fail("no Vorbis audio");
		}

		return out;
	}

	// Sets each page's granule position to the exact sample count at the end of the last packet that ends
	// on it, counted from the block sizes, and rewrites its checksum. Real customs' encoders write these
	// exact values; ffmpeg's Ogg muxer writes approximations (measured: up to 448 samples off on 69 of 742
	// pages). The last page keeps its own value: it marks where the audio ends. Returns the pages changed.
	inline std::size_t fix_vorbis_granules(std::vector<std::uint8_t>& ogg, vorbis_layout& layout)
	{
		std::size_t changed = 0;

		for (std::size_t i = 0; i + 1 < layout.pages.size(); i++)
		{
			ogg_page_ref& page = layout.pages[i];

			if (page.last_packet < 3)
			{
				continue;
			}

			const std::int64_t exact = static_cast<std::int64_t>(layout.end_sample[static_cast<std::size_t>(page.last_packet)]);

			if (page.granule == exact)
			{
				continue;
			}

			std::uint8_t* p = ogg.data() + page.offset;
			put_le64(p + 6, static_cast<std::uint64_t>(exact));
			put_le32(p + 22, ogg_page_crc(p, page.size));
			page.granule = exact;
			changed++;
		}

		return changed;
	}

	// The seek map: map version 0x10, chunk size, entry count, then one (byte offset into the Ogg data,
	// sample) pair per 20000 samples. Matches the maps in real customs (25 packages, 12492 of 12492
	// entries): seek points every 0x8000 bytes while a whole 0x8000 remain; each point's sample is the
	// first one a decoder can output when it starts there, which is the granule of the page holding the
	// point plus the overlap of its last packet with the next one (what libvorbisfile reports after a raw
	// seek); each entry is the last point at or before the entry's sample. Entry count: ceil(samples /
	// 20000), as some of those packages have (others stop earlier).
	inline std::vector<std::uint8_t> make_mogg_map(const std::vector<std::uint8_t>& ogg, const vorbis_layout& layout)
	{
		if (layout.pages.empty())
		{
			return {};
		}

		const std::int64_t last_granule = layout.pages.back().granule;
		const std::uint64_t total = last_granule > 0 ? static_cast<std::uint64_t>(last_granule) : layout.end_sample.back();
		const std::uint64_t slots = std::max<std::uint64_t>(1, (total + mogg_chunk_size - 1) / mogg_chunk_size);

		std::vector<std::pair<std::uint64_t, std::uint64_t>> seek_points{{0, 0}};
		std::size_t pi = 0;
		std::int64_t holder = -1; // the last page before the point that ends a packet

		for (std::uint64_t b = mogg_seek_increment; b + mogg_seek_increment <= ogg.size(); b += mogg_seek_increment)
		{
			while (pi < layout.pages.size() && layout.pages[pi].offset < b)
			{
				if (layout.pages[pi].last_packet >= 0)
				{
					holder = static_cast<std::int64_t>(pi);
				}

				pi++;
			}

			if (pi == layout.pages.size())
			{
				break;
			}

			std::uint64_t sample = 0;

			if (holder >= 0)
			{
				const ogg_page_ref& page = layout.pages[static_cast<std::size_t>(holder)];
				const std::size_t a = static_cast<std::size_t>(page.last_packet);

				if (a >= 3 && page.granule >= 0)
				{
					sample = static_cast<std::uint64_t>(page.granule);

					if (a + 1 < layout.block_size.size())
					{
						sample += layout.block_size[a] / 4 + layout.block_size[a + 1] / 4;
					}
				}
			}

			seek_points.emplace_back(b, sample);
		}

		std::vector<std::uint8_t> map(12 + slots * 8);
		put_le32(map.data(), 0x10);
		put_le32(map.data() + 4, mogg_chunk_size);
		put_le32(map.data() + 8, static_cast<std::uint32_t>(slots));

		std::size_t si = 0;
		std::pair<std::uint64_t, std::uint64_t> best = seek_points.front();

		for (std::uint64_t i = 0; i < slots; i++)
		{
			while (si < seek_points.size() && seek_points[si].second <= i * mogg_chunk_size)
			{
				best = seek_points[si++];
			}

			put_le32(map.data() + 12 + i * 8, static_cast<std::uint32_t>(best.first));
			put_le32(map.data() + 16 + i * 8, static_cast<std::uint32_t>(best.second));
		}

		return map;
	}

	// Counter mode as Onyx's VorbisEncrypter.cpp does it: the counter is the IV as two little-endian
	// u64 words, plus (position in the Ogg data / 16) added to the low word, with a carry into the high
	// word. data[from..] is the Ogg data. encrypt_block(in16, out16) is AES-128 encryption with
	// mogg_0b_key. The same call encrypts and decrypts.
	template <typename EncryptBlock>
	void mogg_ctr_crypt(std::vector<std::uint8_t>& data, std::size_t from, const std::array<std::uint8_t, 16>& iv, EncryptBlock&& encrypt_block)
	{
		const std::uint64_t iv_lo = get_le64(iv.data());
		const std::uint64_t iv_hi = get_le64(iv.data() + 8);
		const std::size_t size = data.size() - from;

		for (std::size_t block = 0; block * 16 < size; block++)
		{
			const std::uint64_t lo = iv_lo + block;
			const std::uint64_t hi = iv_hi + (lo < iv_lo ? 1 : 0);

			std::array<std::uint8_t, 16> counter{};
			put_le64(counter.data(), lo);
			put_le64(counter.data() + 8, hi);

			std::array<std::uint8_t, 16> keystream{};
			encrypt_block(counter.data(), keystream.data());

			for (std::size_t i = 0; i < 16 && block * 16 + i < size; i++)
			{
				data[from + block * 16 + i] ^= keystream[i];
			}
		}
	}

	// [version][ogg offset][map][(0x0B: 16-byte IV)][Ogg data, encrypted for 0x0B], with the Ogg page
	// granules made exact first. Empty, with the reason in *error, if the data is not one Vorbis stream.
	template <typename EncryptBlock>
	std::vector<std::uint8_t> wrap_mogg(std::vector<std::uint8_t> ogg, bool encrypt, const std::array<std::uint8_t, 16>& iv, EncryptBlock&& encrypt_block,
		std::string* error = nullptr, std::size_t* granules_fixed = nullptr)
	{
		vorbis_layout layout = parse_vorbis(ogg);

		if (!layout.error.empty())
		{
			if (error)
			{
				*error = layout.error;
			}

			return {};
		}

		const std::size_t fixed = fix_vorbis_granules(ogg, layout);

		if (granules_fixed)
		{
			*granules_fixed = fixed;
		}

		const std::vector<std::uint8_t> map = make_mogg_map(ogg, layout);

		const std::size_t header_size = 8 + map.size() + (encrypt ? 16 : 0);
		std::vector<std::uint8_t> out(header_size);
		put_le32(out.data(), encrypt ? 0x0B : 0x0A);
		put_le32(out.data() + 4, static_cast<std::uint32_t>(header_size));
		std::memcpy(out.data() + 8, map.data(), map.size());

		if (encrypt)
		{
			std::memcpy(out.data() + 8 + map.size(), iv.data(), iv.size());
			mogg_ctr_crypt(ogg, 0, iv, encrypt_block);
		}

		out.insert(out.end(), ogg.begin(), ogg.end());
		return out;
	}

	// A package's MOGG for the PS3: 0x0B stays as it is; 0x0A is encrypted as 0x0B (Onyx: PS3 RB3
	// cannot play 0x0A) unless keep_0a, keeping the package's own seek map. Empty if malformed.
	template <typename EncryptBlock>
	std::vector<std::uint8_t> package_mogg_for_ps3(std::vector<std::uint8_t> mogg, bool keep_0a, const std::array<std::uint8_t, 16>& iv, EncryptBlock&& encrypt_block)
	{
		if (mogg.size() < 8)
		{
			return {};
		}

		const std::uint32_t version = get_le32(mogg.data());
		const std::uint32_t ogg_offset = get_le32(mogg.data() + 4);

		if ((version != 0x0A && version != 0x0B) || ogg_offset < 8 || ogg_offset > mogg.size())
		{
			return {};
		}

		if (version == 0x0B || keep_0a)
		{
			return mogg;
		}

		std::vector<std::uint8_t> out(ogg_offset + iv.size());
		put_le32(out.data(), 0x0B);
		put_le32(out.data() + 4, static_cast<std::uint32_t>(ogg_offset + iv.size()));
		std::memcpy(out.data() + 8, mogg.data() + 8, ogg_offset - 8);
		std::memcpy(out.data() + ogg_offset, iv.data(), iv.size());
		out.insert(out.end(), mogg.begin() + ogg_offset, mogg.end());
		mogg_ctr_crypt(out, ogg_offset + iv.size(), iv, encrypt_block);
		return out;
	}

	// ---- Text from song.ini ----

	// song.ini's bytes as UTF-8 text, decoded as YARG decodes them (YARG.Core, MIT, read for behaviour:
	// YARGTextReader.cs): UTF-16 when it starts with a UTF-16 byte-order mark (either order), else UTF-8
	// (a UTF-8 mark dropped), and Latin-1 when the bytes are not valid UTF-8. YARG switches to Latin-1
	// at the first string that fails; this decides for the whole file, which differs only for a file
	// mixing valid multi-byte UTF-8 with invalid bytes.
	inline bool valid_utf8(std::string_view text)
	{
		for (std::size_t i = 0; i < text.size();)
		{
			const auto c = static_cast<std::uint8_t>(text[i]);
			const std::size_t n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;

			if (!n || i + n > text.size())
			{
				return false;
			}

			std::uint32_t code = n == 1 ? c : c & (0x7F >> n);

			for (std::size_t k = 1; k < n; k++)
			{
				const auto b = static_cast<std::uint8_t>(text[i + k]);

				if ((b & 0xC0) != 0x80)
				{
					return false;
				}

				code = code << 6 | (b & 0x3F);
			}

			// overlong forms, surrogates and values past Unicode are invalid, as a strict decoder has them
			if ((n == 2 && code < 0x80) || (n == 3 && code < 0x800) || (n == 4 && code < 0x10000) || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
			{
				return false;
			}

			i += n;
		}

		return true;
	}

	inline void append_utf8(std::string& out, std::uint32_t code)
	{
		if (code < 0x80)
		{
			out += static_cast<char>(code);
		}
		else if (code < 0x800)
		{
			out += static_cast<char>(0xC0 | code >> 6);
			out += static_cast<char>(0x80 | (code & 0x3F));
		}
		else if (code < 0x10000)
		{
			out += static_cast<char>(0xE0 | code >> 12);
			out += static_cast<char>(0x80 | (code >> 6 & 0x3F));
			out += static_cast<char>(0x80 | (code & 0x3F));
		}
		else
		{
			out += static_cast<char>(0xF0 | code >> 18);
			out += static_cast<char>(0x80 | (code >> 12 & 0x3F));
			out += static_cast<char>(0x80 | (code >> 6 & 0x3F));
			out += static_cast<char>(0x80 | (code & 0x3F));
		}
	}

	inline std::string text_to_utf8(std::string_view bytes)
	{
		std::string out;

		if (bytes.size() >= 2 && ((bytes[0] == '\xFF' && bytes[1] == '\xFE') || (bytes[0] == '\xFE' && bytes[1] == '\xFF')))
		{
			const bool little = bytes[0] == '\xFF';

			for (std::size_t i = 2; i + 1 < bytes.size(); i += 2)
			{
				const auto unit = [&](std::size_t at)
				{
					const auto a = static_cast<std::uint8_t>(bytes[at]), b = static_cast<std::uint8_t>(bytes[at + 1]);
					return static_cast<std::uint32_t>(little ? a | b << 8 : a << 8 | b);
				};

				std::uint32_t code = unit(i);

				if (code >= 0xD800 && code <= 0xDBFF && i + 3 < bytes.size() && unit(i + 2) >= 0xDC00 && unit(i + 2) <= 0xDFFF)
				{
					code = 0x10000 + ((code - 0xD800) << 10) + (unit(i + 2) - 0xDC00);
					i += 2;
				}
				else if (code >= 0xD800 && code <= 0xDFFF)
				{
					code = 0xFFFD; // a lone surrogate, as .NET decodes one
				}

				append_utf8(out, code);
			}

			return out;
		}

		if (bytes.starts_with("\xEF\xBB\xBF"))
		{
			bytes.remove_prefix(3);
		}

		if (valid_utf8(bytes))
		{
			return std::string(bytes);
		}

		for (const char c : bytes)
		{
			append_utf8(out, static_cast<std::uint8_t>(c));
		}

		return out;
	}

	// Clone Hero and YARG show song.ini text with TextMeshPro rich-text tags (<color=#f00>, <b>...); Rock
	// Band would show the tags. Stripped as YARG strips them (YARG.Core, MIT, read for behaviour:
	// RichTextUtils.StripRichTextTags): each span from a '<' to the next '>' goes when it starts with
	// "<tag=", "<tag>" or "</tag>" for one of TextMeshPro's tag names (case as written); any other
	// span, such as "<3", stays.
	inline std::string strip_rich_text(std::string_view text)
	{
		static constexpr std::string_view tags[] = {"align", "allcaps", "alpha", "b", "br", "color", "cspace", "font", "font-weight", "gradient", "i",
			"indent", "line-height", "line-indent", "link", "lowercase", "margin", "mark", "mspace", "noparse", "nobr", "page", "pos", "rotate", "size",
			"smallcaps", "space", "sprite", "s", "style", "sub", "sup", "u", "uppercase", "voffset", "width"};
		std::string out;
		std::size_t position = 0;

		while (position < text.size())
		{
			const std::size_t open = text.find('<', position);
			const std::size_t close = open == std::string_view::npos ? open : text.find('>', open);

			if (close == std::string_view::npos)
			{
				out += text.substr(position);
				break;
			}

			const std::string_view span = text.substr(open, close + 1 - open);
			bool tag = false;

			for (const std::string_view name : tags)
			{
				const auto starts = [&](std::string_view head, std::string_view tail)
				{
					return span.size() >= head.size() + name.size() + tail.size() && span.substr(0, head.size()) == head && span.substr(head.size(), name.size()) == name &&
						span.substr(head.size() + name.size(), tail.size()) == tail;
				};

				tag |= starts("<", "=") || starts("<", ">") || starts("</", ">");
			}

			out += text.substr(position, (tag ? open : close + 1) - position);
			position = close + 1;
		}

		return out;
	}

	// ---- Clone Hero .sng containers ----
	//
	// A .sng holds a song folder in one file. Layout from its published specification (mdsitton/SngFileFormat,
	// MIT), which YARG's reader (YARG.Core IO/SngHandler, MIT) agrees with; all numbers are little-endian:
	//   "SNGPKG", u32 version, 16 mask bytes;
	//   metadata: u64 length (of what follows), u64 count, then count x (i32 length, key, i32 length, value);
	//   file index: u64 length, u64 count, then count x (u8 length, name, u64 size, u64 offset from the
	//   start of the .sng);
	//   file data: u64 length, then each file's bytes, masked: byte i of a file is xored with
	//   mask[i % 16] ^ (i & 0xFF).
	// The metadata pairs are song.ini's keys and values; song.ini itself is not among the files.

	struct sng_entry
	{
		std::string name;         // relative path, '/' between folders
		std::uint64_t size = 0;
		std::uint64_t offset = 0; // from the start of the .sng
	};

	struct sng_index
	{
		std::uint32_t version = 0;
		std::array<std::uint8_t, 16> mask{};
		std::vector<std::pair<std::string, std::string>> metadata;
		std::vector<sng_entry> files;
	};

	// Reads a .sng's header, metadata and file index through `read(offset, destination, size)`, which
	// returns false when those bytes are not there. Refuses anything that does not fit `file_size`, and
	// file names that could leave the folder they are unpacked into (absolute, "..", a drive, a backslash).
	inline bool parse_sng(const std::function<bool(std::uint64_t, void*, std::size_t)>& read, std::uint64_t file_size, sng_index& out, std::string* error = nullptr)
	{
		const auto fail = [&](const char* why)
		{
			if (error)
			{
				*error = why;
			}

			return false;
		};

		const auto u32le = [](const std::uint8_t* b) { return static_cast<std::uint32_t>(b[0] | b[1] << 8 | b[2] << 16 | static_cast<std::uint32_t>(b[3]) << 24); };
		const auto u64le = [](const std::uint8_t* b)
		{
			std::uint64_t v = 0;

			for (int i = 7; i >= 0; i--)
			{
				v = v << 8 | b[i];
			}

			return v;
		};

		out = {};
		std::uint8_t head[6 + 4 + 16 + 8];

		if (file_size < sizeof(head) || !read(0, head, sizeof(head)) || std::memcmp(head, "SNGPKG", 6) != 0)
		{
			return fail("not a .sng (no SNGPKG header)");
		}

		out.version = u32le(head + 6);
		std::memcpy(out.mask.data(), head + 10, 16);

		// Reads one section (its u64 length at `at`) into `body`, and returns where the next one starts
		const auto section = [&](std::uint64_t at, std::vector<std::uint8_t>& body, std::uint64_t& next)
		{
			std::uint8_t len[8];

			if (at + 8 > file_size || !read(at, len, 8))
			{
				return false;
			}

			const std::uint64_t length = u64le(len);

			if (length < 8 || length > file_size - at - 8 || length > (std::uint64_t{1} << 30))
			{
				return false;
			}

			body.resize(static_cast<std::size_t>(length));
			next = at + 8 + length;
			return read(at + 8, body.data(), body.size());
		};

		std::vector<std::uint8_t> meta, index;
		std::uint64_t index_at = 0, data_at = 0;

		if (!section(26, meta, index_at))
		{
			return fail("its metadata section does not fit the file");
		}

		if (!section(index_at, index, data_at))
		{
			return fail("its file index does not fit the file");
		}

		// Metadata: u64 count, then length-prefixed key and value strings
		{
			const std::uint64_t count = u64le(meta.data());
			std::size_t pos = 8;

			const auto string = [&](std::string& s)
			{
				if (pos + 4 > meta.size())
				{
					return false;
				}

				const std::uint32_t n = u32le(meta.data() + pos);
				pos += 4;

				if (n > meta.size() - pos)
				{
					return false;
				}

				s.assign(reinterpret_cast<const char*>(meta.data() + pos), n);
				pos += n;
				return true;
			};

			for (std::uint64_t i = 0; i < count; i++)
			{
				std::string key, value;

				if (!string(key) || !string(value))
				{
					return fail("its metadata is cut short");
				}

				out.metadata.emplace_back(std::move(key), std::move(value));
			}
		}

		// File index: u64 count, then (u8 name length, name, u64 size, u64 offset)
		{
			const std::uint64_t count = u64le(index.data());
			std::size_t pos = 8;

			for (std::uint64_t i = 0; i < count; i++)
			{
				if (pos >= index.size())
				{
					return fail("its file index is cut short");
				}

				const std::size_t n = index[pos++];

				if (n > index.size() - pos || index.size() - pos - n < 16)
				{
					return fail("its file index is cut short");
				}

				sng_entry e;
				e.name.assign(reinterpret_cast<const char*>(index.data() + pos), n);
				pos += n;
				e.size = u64le(index.data() + pos);
				e.offset = u64le(index.data() + pos + 8);
				pos += 16;

				if (e.offset > file_size || e.size > file_size - e.offset)
				{
					return fail("a file in it runs past its end");
				}

				const bool unsafe = e.name.empty() || e.name.front() == '/' || e.name.find('\\') != std::string::npos || e.name.find(':') != std::string::npos ||
				                    e.name == ".." || e.name.starts_with("../") || e.name.find("/../") != std::string::npos || e.name.ends_with("/..");

				if (unsafe)
				{
					return fail("a file name in it would leave the song's folder");
				}

				out.files.push_back(std::move(e));
			}
		}

		return true;
	}

	// Unmasks `size` bytes of a file stored in a .sng, `position` being where in that file they start
	inline void sng_unmask(std::uint8_t* data, std::size_t size, const std::array<std::uint8_t, 16>& mask, std::uint64_t position)
	{
		for (std::size_t k = 0; k < size; k++)
		{
			const std::uint64_t i = position + k;
			data[k] ^= static_cast<std::uint8_t>(mask[i % 16] ^ (i & 0xFF));
		}
	}

	// song.ini text for a .sng's metadata (line breaks inside a value become spaces)
	inline std::string sng_song_ini(const sng_index& sng)
	{
		std::string out = "[song]\n";

		for (const auto& [key, value] : sng.metadata)
		{
			std::string v = value;
			std::replace(v.begin(), v.end(), '\r', ' ');
			std::replace(v.begin(), v.end(), '\n', ' ');
			out += key + " = " + v + "\n";
		}

		return out;
	}

	// ---- Album art ----
	//
	// A Rock Band image (png_xbox, png_ps3) is a 32-byte header followed by DXT blocks, largest image
	// first, then its mipmaps. The header, measured on the 35 customs' png_xbox files: u8 version (1),
	// u8 bits per pixel (4 for DXT1, 8 for DXT5), u32 LE format (8 DXT1, 0x18 DXT5), u8 mipmap count,
	// u16 LE width, u16 LE height, u16 LE bytes per line, then zeros. The PS3 file has the same header
	// and the blocks in DDS order, the Xbox one every 16-bit word byte-swapped (relayed from Onyx's
	// source, not measured: no png_ps3 file is at hand).
	inline constexpr std::size_t art_header_size = 32;

	// Converts a png_xbox to a png_ps3 in place; false (unchanged) if the header is not one seen in customs
	inline bool png_xbox_to_ps3(std::vector<std::uint8_t>& data)
	{
		if (data.size() < art_header_size + 8 || (data.size() - art_header_size) % 2 || data[0] != 1 ||
			!((data[1] == 4 && data[2] == 0x08) || (data[1] == 8 && data[2] == 0x18)) || data[3] || data[4] || data[5])
		{
			return false;
		}

		for (std::size_t i = art_header_size; i + 1 < data.size(); i += 2)
		{
			std::swap(data[i], data[i + 1]);
		}

		return true;
	}

	namespace detail
	{
		// Area-averaging resize of an RGB image (3 bytes per pixel) to size x size, for both directions
		inline std::vector<float> resize_rgb(const std::uint8_t* rgb, std::uint32_t width, std::uint32_t height, std::uint32_t size)
		{
			// Each output pixel along an axis covers [i * n / size, (i + 1) * n / size) of the input
			const auto weights = [size](std::uint32_t n)
			{
				std::vector<std::vector<std::pair<std::uint32_t, float>>> w(size);

				for (std::uint32_t i = 0; i < size; i++)
				{
					const double a = static_cast<double>(i) * n / size, b = static_cast<double>(i + 1) * n / size;

					for (std::uint32_t j = static_cast<std::uint32_t>(a); j < n && j < b; j++)
					{
						const double overlap = std::min<double>(b, j + 1) - std::max<double>(a, j);

						if (overlap > 0)
						{
							w[i].emplace_back(j, static_cast<float>(overlap / (b - a)));
						}
					}
				}

				return w;
			};

			const auto wx = weights(width), wy = weights(height);
			std::vector<float> rows(static_cast<std::size_t>(height) * size * 3);

			for (std::uint32_t y = 0; y < height; y++)
			{
				for (std::uint32_t x = 0; x < size; x++)
				{
					for (const auto& [j, w] : wx[x])
					{
						for (int c = 0; c < 3; c++)
						{
							rows[(static_cast<std::size_t>(y) * size + x) * 3 + c] += w * rgb[(static_cast<std::size_t>(y) * width + j) * 3 + c];
						}
					}
				}
			}

			std::vector<float> out(static_cast<std::size_t>(size) * size * 3);

			for (std::uint32_t y = 0; y < size; y++)
			{
				for (const auto& [j, w] : wy[y])
				{
					for (std::uint32_t i = 0; i < size * 3; i++)
					{
						out[static_cast<std::size_t>(y) * size * 3 + i] += w * rows[static_cast<std::size_t>(j) * size * 3 + i];
					}
				}
			}

			return out;
		}
	}

	// A png_ps3 from an RGB image (3 bytes per pixel, any size): 256x256 DXT1 with mipmaps down to 4x4,
	// 43,720 bytes, laid out as Onyx writes its PS3 art (relayed) and as two of the customs' png_xbox
	// files are sized (measured); the header is the customs' DXT1 one byte for byte. encode_block turns 16
	// RGBA pixels (reading order, 64 bytes) into one 8-byte DXT1 block in DDS order (the layer passes
	// stb_dxt's encoder).
	inline std::vector<std::uint8_t> make_png_ps3(const std::uint8_t* rgb, std::uint32_t width, std::uint32_t height, const std::function<void(const std::uint8_t* rgba, std::uint8_t* block)>& encode_block)
	{
		constexpr std::uint32_t size = 256;
		std::vector<std::uint8_t> out{0x01, 0x04, 0x08, 0x00, 0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x01, 0x80};
		out.resize(art_header_size);

		if (!rgb || !width || !height || !encode_block)
		{
			return {};
		}

		std::vector<float> level = detail::resize_rgb(rgb, width, height, size);

		for (std::uint32_t s = size; s >= 4; s /= 2)
		{
			for (std::uint32_t by = 0; by < s; by += 4)
			{
				for (std::uint32_t bx = 0; bx < s; bx += 4)
				{
					std::uint8_t px[64];

					for (std::uint32_t i = 0; i < 16; i++)
					{
						for (int c = 0; c < 3; c++)
						{
							px[i * 4 + c] = static_cast<std::uint8_t>(std::clamp(std::lround(level[((static_cast<std::size_t>(by) + i / 4) * s + bx + i % 4) * 3 + c]), 0L, 255L));
						}

						px[i * 4 + 3] = 255;
					}

					const std::size_t at = out.size();
					out.resize(at + 8);
					encode_block(px, out.data() + at);
				}
			}

			if (s > 4)
			{
				// The next mipmap: each pixel the mean of a 2x2 square
				const std::uint32_t half = s / 2;
				std::vector<float> next(static_cast<std::size_t>(half) * half * 3);

				for (std::uint32_t y = 0; y < half; y++)
				{
					for (std::uint32_t x = 0; x < half; x++)
					{
						for (int c = 0; c < 3; c++)
						{
							const auto at = [&](std::uint32_t yy, std::uint32_t xx) { return level[(static_cast<std::size_t>(yy) * s + xx) * 3 + c]; };
							next[(static_cast<std::size_t>(y) * half + x) * 3 + c] = (at(2 * y, 2 * x) + at(2 * y, 2 * x + 1) + at(2 * y + 1, 2 * x) + at(2 * y + 1, 2 * x + 1)) / 4;
						}
					}
				}

				level = std::move(next);
			}
		}

		return out;
	}

	// ---- Lipsync milo ----

	namespace detail
	{
		// The ObjectDir body that every lipsync milo inside 35 measured customs carries, byte for byte (one
		// variant across all of them): six header words (27 is the ObjectDir version; the next four are
		// zero; 7 is the viewport count), seven editor viewports (a 3x3 rotation and a translation each, as
		// float bit patterns: a perspective camera and six axis views 768 units out), then a tail of flags.
		constexpr std::uint32_t lipsync_dir_head[6]{27, 2, 0, 0, 0, 7};

		constexpr std::uint32_t lipsync_dir_viewports[7][12]{
			{0x3F3504F3, 0xBF3504F3, 0x00000000, 0x3F13CD3A, 0x3F13CD3A, 0xBF13CD3A, 0x3ED105EB, 0x3ED105EB, 0x3F5105EB, 0xC3DDB3D7, 0xC3DDB3D7, 0x43DDB3D7}, // 0.707107 -0.707107 0 0.57735 0.57735 -0.57735 0.408248 0.408248 0.816497 -443.405 -443.405 443.405
			{0x00000000, 0xBF800000, 0x00000000, 0x3F800000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3F800000, 0xC4400000, 0x00000000, 0x00000000}, // 0 -1 0 1 0 0 0 0 1 -768 0 0
			{0x00000000, 0x3F800000, 0x00000000, 0xBF800000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3F800000, 0x44400000, 0x00000000, 0x00000000}, // 0 1 0 -1 0 0 0 0 1 768 0 0
			{0x3F800000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xBF800000, 0x00000000, 0x3F800000, 0x00000000, 0x00000000, 0x00000000, 0x44400000}, // 1 0 0 0 0 -1 0 1 0 0 0 768
			{0x3F800000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3F800000, 0x00000000, 0xBF800000, 0x00000000, 0x00000000, 0x00000000, 0xC4400000}, // 1 0 0 0 0 1 0 -1 0 0 0 -768
			{0x3F800000, 0x00000000, 0x00000000, 0x00000000, 0x3F800000, 0x00000000, 0x00000000, 0x00000000, 0x3F800000, 0x00000000, 0xC4400000, 0x00000000}, // 1 0 0 0 1 0 0 0 1 0 -768 0
			{0xBF800000, 0x00000000, 0x00000000, 0x00000000, 0xBF800000, 0x00000000, 0x00000000, 0x00000000, 0x3F800000, 0x00000000, 0x44400000, 0x00000000}, // -1 0 0 0 -1 0 0 0 1 0 768 0
		};

		constexpr std::uint8_t lipsync_dir_tail[31]{0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	}

	// A lipsync milo that moves nothing: an ObjectDir "lipsync" holding one CharLipSync, "song.lipsync",
	// whose frames change no viseme. Same layout as every milo in the 35 measured customs: milo version
	// 28, big-endian, one uncompressed block under the 0xCABEDEAF magic with its data at 0x810, the
	// directory body above, each object ended by 0xADDEADDE. The viseme set is the smallest they use (4
	// names), and frames is meant to be 30 per second of song: the customs have 27.6-29.7 per second,
	// since their lipsync stops at the last sung word.
	inline std::vector<std::uint8_t> make_empty_lipsync_milo(std::uint32_t frames)
	{
		std::vector<std::uint8_t> raw;

		const auto u32 = [&](std::uint32_t v)
		{
			for (int i = 3; i >= 0; i--)
			{
				raw.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
			}
		};

		const auto str = [&](std::string_view text)
		{
			u32(static_cast<std::uint32_t>(text.size()));
			raw.insert(raw.end(), text.begin(), text.end());
		};

		constexpr std::string_view dir_name = "lipsync";
		constexpr std::string_view entry_name = "song.lipsync";
		constexpr std::uint32_t object_end = 0xADDEADDE;

		// Directory: its name and entries, then the string table size the customs give (2 + 2 per entry
		// strings; each name's length plus one)
		u32(28);
		str("ObjectDir");
		str(dir_name);
		u32(2 + 2 * 1);
		u32(static_cast<std::uint32_t>(dir_name.size() + 1 + entry_name.size() + 1));
		u32(1);
		str("CharLipSync");
		str(entry_name);

		for (const std::uint32_t word : detail::lipsync_dir_head)
		{
			u32(word);
		}

		for (const auto& viewport : detail::lipsync_dir_viewports)
		{
			for (const std::uint32_t word : viewport)
			{
				u32(word);
			}
		}

		raw.insert(raw.end(), std::begin(detail::lipsync_dir_tail), std::end(detail::lipsync_dir_tail));
		u32(object_end);

		// song.lipsync: the 17-byte object header every custom has, the visemes, then one byte per frame
		// (the number of viseme changes in it, 0 here), and a closing zero word
		u32(1);
		u32(2);
		u32(0);
		u32(0);
		raw.push_back(0);

		constexpr std::string_view visemes[]{"Blink", "Brow_aggressive", "Brow_down", "Squint"};
		u32(static_cast<std::uint32_t>(std::size(visemes)));

		for (const std::string_view viseme : visemes)
		{
			str(viseme);
		}

		u32(frames);
		u32(frames);
		raw.insert(raw.end(), frames, 0);
		u32(0);
		u32(object_end);

		// Container: magic, data offset, block count, largest block, block sizes, zero padding
		std::vector<std::uint8_t> out(0x810);
		put_le32(out.data(), 0xCABEDEAF);
		put_le32(out.data() + 4, 0x810);
		put_le32(out.data() + 8, 1);
		put_le32(out.data() + 12, static_cast<std::uint32_t>(raw.size()));
		put_le32(out.data() + 16, static_cast<std::uint32_t>(raw.size()));
		out.insert(out.end(), raw.begin(), raw.end());
		return out;
	}

	// ---- Audio file headers ----

	// Bytes an ID3v2 tag takes at the start of an MP3 (0 when there is none)
	inline std::size_t id3v2_size(const std::uint8_t* p, std::size_t size)
	{
		if (size < 10 || std::memcmp(p, "ID3", 3) != 0 || ((p[6] | p[7] | p[8] | p[9]) & 0x80))
		{
			return 0;
		}

		const std::size_t body = std::size_t{p[6]} << 21 | std::size_t{p[7]} << 14 | std::size_t{p[8]} << 7 | p[9];
		return 10 + body + ((p[5] & 0x10) ? 10 : 0);
	}

	namespace detail
	{
		struct mp3_frame
		{
			std::size_t length = 0;
			std::uint32_t channels = 0;
			std::uint32_t key = 0; // version, layer and sample rate bits, equal in every frame of a stream
			std::uint32_t rate = 0;
			std::uint32_t samples = 0; // per frame
		};

		// An MPEG audio layer III frame header at p[at]
		inline bool mp3_frame_at(const std::uint8_t* p, std::size_t size, std::size_t at, mp3_frame& out)
		{
			if (at + 4 > size)
			{
				return false;
			}

			const std::uint32_t h = std::uint32_t{p[at]} << 24 | std::uint32_t{p[at + 1]} << 16 | std::uint32_t{p[at + 2]} << 8 | p[at + 3];
			const std::uint32_t version = (h >> 19) & 3; // 0: MPEG 2.5, 1: reserved, 2: MPEG 2, 3: MPEG 1
			const std::uint32_t layer = (h >> 17) & 3;   // 1: layer III
			const std::uint32_t bitrate_index = (h >> 12) & 15;
			const std::uint32_t rate_index = (h >> 10) & 3;

			if ((h & 0xFFE00000) != 0xFFE00000 || version == 1 || layer != 1 || bitrate_index == 0 || bitrate_index == 15 || rate_index == 3)
			{
				return false;
			}

			constexpr std::uint32_t rates[3]{44100, 48000, 32000};
			constexpr std::uint32_t kbps_v1[15]{0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
			constexpr std::uint32_t kbps_v2[15]{0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
			const std::uint32_t rate = rates[rate_index] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
			const std::uint32_t kbps = version == 3 ? kbps_v1[bitrate_index] : kbps_v2[bitrate_index];

			out.length = (version == 3 ? 144000 : 72000) * kbps / rate + ((h >> 9) & 1);
			out.channels = ((h >> 6) & 3) == 3 ? 1 : 2;
			out.key = h & 0xFFFE0C00;
			out.rate = rate;
			out.samples = version == 3 ? 1152 : 576;
			return out.length >= 4;
		}
	}

	// Duration in seconds of an MP3 (with any ID3v2 tag already skipped), by walking its frames from the
	// first one that is followed by another of the same stream; bytes that break the chain (a tag in the
	// middle, damage) are skipped until it resumes. 0 when no frame chain is found.
	inline double mp3_duration(const std::uint8_t* p, std::size_t size)
	{
		detail::mp3_frame first{}, next{};
		std::size_t at = 0;

		while (at + 4 <= size && !(detail::mp3_frame_at(p, size, at, first) && detail::mp3_frame_at(p, size, at + first.length, next) && next.key == first.key))
		{
			at++;
		}

		if (at + 4 > size)
		{
			return 0;
		}

		std::uint64_t frames = 0;

		while (at + 4 <= size)
		{
			detail::mp3_frame f{};

			if (detail::mp3_frame_at(p, size, at, f) && f.key == first.key && at + f.length <= size)
			{
				frames++;
				at += f.length;
			}
			else
			{
				at++;
			}
		}

		return static_cast<double>(frames) * first.samples / first.rate;
	}

	// Channel count of an audio file from its first bytes (Ogg Vorbis, Ogg Opus, WAV, or MP3 with any
	// ID3v2 tag already skipped); 0 when the header is not recognised. An MP3 frame counts only when the
	// next frame header follows it, so stray sync bits do not.
	inline std::uint32_t audio_channels(const std::uint8_t* p, std::size_t size)
	{
		if (size >= 28 && std::memcmp(p, "OggS", 4) == 0)
		{
			const std::size_t body = 27 + std::size_t{p[26]};

			if (body + 12 <= size && p[body] == 1 && std::memcmp(p + body + 1, "vorbis", 6) == 0)
			{
				return p[body + 11];
			}

			if (body + 10 <= size && std::memcmp(p + body, "OpusHead", 8) == 0)
			{
				return p[body + 9];
			}

			return 0;
		}

		if (size >= 12 && std::memcmp(p, "RIFF", 4) == 0 && std::memcmp(p + 8, "WAVE", 4) == 0)
		{
			for (std::size_t at = 12; at + 8 <= size;)
			{
				const std::uint32_t length = get_le32(p + at + 4);

				if (std::memcmp(p + at, "fmt ", 4) == 0)
				{
					return at + 12 <= size ? std::uint32_t{p[at + 10]} | std::uint32_t{p[at + 11]} << 8 : 0;
				}

				at += 8 + std::size_t{length} + (length & 1);
			}

			return 0;
		}

		for (std::size_t at = 0; at + 4 <= size; at++)
		{
			detail::mp3_frame frame, next;

			if (detail::mp3_frame_at(p, size, at, frame) && detail::mp3_frame_at(p, size, at + frame.length, next) && next.key == frame.key)
			{
				return frame.channels;
			}
		}

		return 0;
	}

	// ---- Standard MIDI files ----

	struct midi_event
	{
		std::uint32_t tick = 0;
		std::uint8_t status = 0;        // 0xFF meta, 0xF0 / 0xF7 sysex, otherwise a channel status byte
		std::uint8_t meta_type = 0;
		std::vector<std::uint8_t> data; // meta or sysex payload, or the channel event's data bytes

		std::string_view text() const
		{
			return {reinterpret_cast<const char*>(data.data()), data.size()};
		}
	};

	struct midi_track
	{
		std::vector<midi_event> events; // in tick order

		std::string_view name() const
		{
			for (const midi_event& e : events)
			{
				if (e.status == 0xFF && e.meta_type == 0x03)
				{
					return e.text();
				}
			}

			return {};
		}
	};

	struct midi_file
	{
		std::uint16_t format = 1;
		std::uint16_t division = 480;
		std::vector<midi_track> tracks;
	};

	// Parses a format 0 or 1 MIDI file with a ticks-per-beat division; running status is expanded
	inline bool parse_midi(const std::uint8_t* p, std::size_t size, midi_file& out, std::string* error = nullptr)
	{
		const auto fail = [&](const char* why)
		{
			if (error)
			{
				*error = why;
			}

			return false;
		};

		const auto be32 = [&](std::size_t at) { return std::uint32_t{p[at]} << 24 | std::uint32_t{p[at + 1]} << 16 | std::uint32_t{p[at + 2]} << 8 | p[at + 3]; };

		if (size < 14 || std::memcmp(p, "MThd", 4) != 0 || be32(4) < 6)
		{
			return fail("no MThd header");
		}

		out = {};
		out.format = static_cast<std::uint16_t>(p[8] << 8 | p[9]);
		out.division = static_cast<std::uint16_t>(p[12] << 8 | p[13]);

		if (out.format > 1 || out.division == 0 || out.division & 0x8000)
		{
			return fail("not a format 0/1 file with ticks per beat");
		}

		for (std::size_t pos = 8 + std::size_t{be32(4)}; pos + 8 <= size;)
		{
			const std::size_t length = be32(pos + 4);
			const std::size_t body = pos + 8;

			if (body + length > size)
			{
				return fail("track runs past the end of the file");
			}

			pos = body + length;

			if (std::memcmp(p + body - 8, "MTrk", 4) != 0)
			{
				continue;
			}

			midi_track& track = out.tracks.emplace_back();
			const std::size_t end = body + length;
			std::size_t i = body;
			std::uint32_t tick = 0;
			std::uint8_t running = 0;

			const auto vlq = [&](std::uint32_t& value)
			{
				value = 0;

				for (int n = 0; n < 4; n++)
				{
					if (i >= end)
					{
						return false;
					}

					const std::uint8_t b = p[i++];
					value = value << 7 | (b & 0x7F);

					if (!(b & 0x80))
					{
						return true;
					}
				}

				return false;
			};

			while (i < end)
			{
				std::uint32_t delta = 0;

				if (!vlq(delta) || i >= end)
				{
					return fail("bad delta time");
				}

				tick += delta;
				midi_event e;
				e.tick = tick;
				std::uint8_t b = p[i];

				if (b == 0xFF || b == 0xF0 || b == 0xF7)
				{
					e.status = b;
					i++;

					if (b == 0xFF)
					{
						if (i >= end)
						{
							return fail("truncated meta event");
						}

						e.meta_type = p[i++];
					}

					std::uint32_t data_length = 0;

					if (!vlq(data_length) || i + data_length > end)
					{
						return fail("truncated meta or sysex event");
					}

					e.data.assign(p + i, p + i + data_length);
					i += data_length;
					const bool end_of_track = b == 0xFF && e.meta_type == 0x2F;
					track.events.push_back(std::move(e));

					if (end_of_track)
					{
						break;
					}

					continue;
				}

				if (b & 0x80)
				{
					running = b;
					i++;
				}
				else if (!running)
				{
					return fail("data byte with no running status");
				}

				e.status = running;
				const std::size_t count = (running & 0xF0) == 0xC0 || (running & 0xF0) == 0xD0 ? 1 : 2;

				if (running >= 0xF0 || i + count > end)
				{
					return fail("bad channel event");
				}

				e.data.assign(p + i, p + i + count);
				i += count;
				track.events.push_back(std::move(e));
			}
		}

		return true;
	}

	// Writes the file back out (no running status); each track ends with one end-of-track event
	inline std::vector<std::uint8_t> write_midi(const midi_file& midi)
	{
		std::vector<std::uint8_t> out;

		const auto be32 = [&](std::uint32_t v)
		{
			for (int i = 3; i >= 0; i--)
			{
				out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
			}
		};

		const auto vlq = [&](std::uint32_t v)
		{
			std::uint8_t bytes[5];
			int n = 0;

			do
			{
				bytes[n++] = static_cast<std::uint8_t>(v & 0x7F);
				v >>= 7;
			}
			while (v);

			while (n--)
			{
				out.push_back(static_cast<std::uint8_t>(bytes[n] | (n ? 0x80 : 0)));
			}
		};

		out.insert(out.end(), {'M', 'T', 'h', 'd', 0, 0, 0, 6});
		out.push_back(0);
		out.push_back(static_cast<std::uint8_t>(midi.format));
		out.push_back(static_cast<std::uint8_t>(midi.tracks.size() >> 8));
		out.push_back(static_cast<std::uint8_t>(midi.tracks.size()));
		out.push_back(static_cast<std::uint8_t>(midi.division >> 8));
		out.push_back(static_cast<std::uint8_t>(midi.division));

		for (const midi_track& track : midi.tracks)
		{
			out.insert(out.end(), {'M', 'T', 'r', 'k', 0, 0, 0, 0});
			const std::size_t length_at = out.size() - 4;
			std::uint32_t tick = 0;

			for (const midi_event& e : track.events)
			{
				if (e.status == 0xFF && e.meta_type == 0x2F)
				{
					continue;
				}

				vlq(e.tick - tick);
				tick = e.tick;
				out.push_back(e.status);

				if (e.status == 0xFF)
				{
					out.push_back(e.meta_type);
				}

				if (e.status >= 0xF0)
				{
					vlq(static_cast<std::uint32_t>(e.data.size()));
				}

				out.insert(out.end(), e.data.begin(), e.data.end());
			}

			// End of track at the last event's tick, or at the original end-of-track tick if later
			std::uint32_t end_tick = tick;

			if (!track.events.empty() && track.events.back().status == 0xFF && track.events.back().meta_type == 0x2F)
			{
				end_tick = std::max(end_tick, track.events.back().tick);
			}

			vlq(end_tick - tick);
			out.insert(out.end(), {0xFF, 0x2F, 0x00});

			const std::size_t length = out.size() - length_at - 4;

			for (int i = 0; i < 4; i++)
			{
				out[length_at + i] = static_cast<std::uint8_t>(length >> (8 * (3 - i)));
			}
		}

		return out;
	}

	// The drum audio layout a Rock Band MIDI asks for: N of its first "[mix <difficulty> drumsN...]"
	// event in PART DRUMS, or -1. Every measured song uses one N for all difficulties.
	inline int midi_drum_mix(const midi_file& midi)
	{
		for (const midi_track& track : midi.tracks)
		{
			if (track.name() != "PART DRUMS")
			{
				continue;
			}

			for (const midi_event& e : track.events)
			{
				const std::string_view text = e.status == 0xFF && e.meta_type == 0x01 ? e.text() : std::string_view{};

				if (text.size() >= 13 && text.substr(0, 5) == "[mix " && text[6] == ' ' && text.substr(7, 5) == "drums" && text[12] >= '0' && text[12] <= '4')
				{
					return text[12] - '0';
				}
			}
		}

		return -1;
	}

	// Rescales every tick to `division` ticks per beat (Rock Band MIDIs are 480: every measured custom is).
	// A note-off is rounded up and everything else down, so a note keeps a length, and no event goes
	// before the one ahead of it in its track (a rounded-up note-off can otherwise pass a note-on that
	// shared its tick), so the order holds. Event times move by less than one new tick.
	inline void rescale_midi(midi_file& midi, std::uint16_t division = 480)
	{
		if (midi.division == division || !midi.division)
		{
			return;
		}

		for (midi_track& track : midi.tracks)
		{
			std::uint32_t floor_tick = 0;

			for (midi_event& e : track.events)
			{
				const std::uint64_t scaled = std::uint64_t{e.tick} * division;
				const bool off = (e.status & 0xF0) == 0x80 || ((e.status & 0xF0) == 0x90 && e.data.size() == 2 && !e.data[1]);
				e.tick = std::max(floor_tick, static_cast<std::uint32_t>(off ? (scaled + midi.division - 1) / midi.division : scaled / midi.division));
				floor_tick = e.tick;
			}
		}

		midi.division = division;
	}

	// Adds a VENUE track holding the three events every measured custom opens with (lighting, a
	// post-processing look, a camera cut), at the [music_start] event or else at the start. Rock Band 4
	// exports have none; Magma adds a venue to a song without one and Onyx always writes one (relayed:
	// Onyx's Magma.hs and Build/RockBand.hs), and whether Rock Band 3 needs one is not known. Returns
	// false, changing nothing, when the file already has a VENUE track.
	inline bool add_minimal_venue(midi_file& midi)
	{
		std::uint32_t start = 0;

		for (const midi_track& track : midi.tracks)
		{
			if (track.name() == "VENUE")
			{
				return false;
			}
		}

		for (const midi_track& track : midi.tracks)
		{
			if (track.name() != "EVENTS")
			{
				continue;
			}

			for (const midi_event& e : track.events)
			{
				if (e.status == 0xFF && e.meta_type == 0x01 && e.text() == "[music_start]")
				{
					start = e.tick;
					break;
				}
			}
		}

		struct venue_event
		{
			std::uint32_t tick;
			std::uint8_t type;
			std::string_view text;
		};

		const venue_event events[]{{0, 0x03, "VENUE"}, {start, 0x01, "[lighting (intro)]"}, {start, 0x01, "[ProFilm_a.pp]"}, {start, 0x01, "[coop_all_far]"}};
		midi_track venue;

		for (const venue_event& v : events)
		{
			midi_event& e = venue.events.emplace_back();
			e.tick = v.tick;
			e.status = 0xFF;
			e.meta_type = v.type;
			e.data.assign(v.text.begin(), v.text.end());
		}

		midi.tracks.push_back(std::move(venue));
		return true;
	}

	// Makes every "[mix d drumsN...]" event in PART DRUMS name layout `mix` (keeping suffixes such as the
	// disco flip's "d"), or adds "[mix d drums<mix>]" for d = 0..3 at its start when it has none.
	// Returns false when the file has no PART DRUMS.
	inline bool set_drum_mix(midi_file& midi, int mix)
	{
		for (midi_track& track : midi.tracks)
		{
			if (track.name() != "PART DRUMS")
			{
				continue;
			}

			bool found = false;

			for (midi_event& e : track.events)
			{
				const std::string_view text = e.status == 0xFF && e.meta_type == 0x01 ? e.text() : std::string_view{};

				if (text.size() >= 13 && text.substr(0, 5) == "[mix " && text[6] == ' ' && text.substr(7, 5) == "drums" && text[12] >= '0' && text[12] <= '4')
				{
					e.data[12] = static_cast<std::uint8_t>('0' + mix);
					found = true;
				}
			}

			if (!found)
			{
				// After the track name, which stays first
				std::size_t at = 0;

				while (at < track.events.size() && track.events[at].tick == 0 && track.events[at].status == 0xFF && track.events[at].meta_type == 0x03)
				{
					at++;
				}

				for (int d = 3; d >= 0; d--)
				{
					const std::string text = "[mix " + std::to_string(d) + " drums" + std::to_string(mix) + "]";
					midi_event e;
					e.status = 0xFF;
					e.meta_type = 0x01;
					e.data.assign(text.begin(), text.end());
					track.events.insert(track.events.begin() + static_cast<std::ptrdiff_t>(at), std::move(e));
				}
			}

			return true;
		}

		return false;
	}

	// ---- Lead-in before the first note ----

	namespace detail
	{
		// Every tempo event in the file, by tick (format 1 keeps them in track 0, but any track counts)
		inline std::vector<std::pair<std::uint32_t, std::uint32_t>> midi_tempos(const midi_file& midi)
		{
			std::vector<std::pair<std::uint32_t, std::uint32_t>> tempos;

			for (const midi_track& track : midi.tracks)
			{
				for (const midi_event& e : track.events)
				{
					if (e.status == 0xFF && e.meta_type == 0x51 && e.data.size() == 3)
					{
						tempos.emplace_back(e.tick, std::uint32_t{e.data[0]} << 16 | std::uint32_t{e.data[1]} << 8 | e.data[2]);
					}
				}
			}

			std::stable_sort(tempos.begin(), tempos.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
			return tempos;
		}

		// Seconds from the start to a tick, given the tempo events sorted by tick (120 BPM before the first)
		inline double tick_seconds(const std::vector<std::pair<std::uint32_t, std::uint32_t>>& tempos, std::uint32_t division, std::uint32_t target)
		{
			double seconds = 0;
			std::uint32_t tick = 0;
			std::uint32_t micros = 500000;

			for (const auto& [at, value] : tempos)
			{
				if (at >= target)
				{
					break;
				}

				seconds += static_cast<double>(at - tick) * micros / division / 1e6;
				tick = at;
				micros = value;
			}

			return seconds + static_cast<double>(target - tick) * micros / division / 1e6;
		}

		// The pitches that are notes to play in a Rock Band track (not markers or animations)
		inline bool is_playable_note(std::string_view track, std::uint8_t pitch)
		{
			if (track == "PART VOCALS" || track.substr(0, 4) == "HARM")
			{
				return pitch >= 36 && pitch <= 84;
			}

			if (track.substr(0, 15) == "PART REAL_KEYS_")
			{
				return pitch >= 48 && pitch <= 72;
			}

			if (track.substr(0, 15) == "PART REAL_GUITA" || track.substr(0, 14) == "PART REAL_BASS")
			{
				return (pitch >= 24 && pitch <= 29) || (pitch >= 48 && pitch <= 53) || (pitch >= 72 && pitch <= 77) || (pitch >= 96 && pitch <= 101);
			}

			if (track.substr(0, 5) == "PART " && track.find("ANIM") == std::string_view::npos)
			{
				return pitch >= 60 && pitch <= 100;
			}

			return false;
		}
	}

	// Seconds from the start of the song to its first note on any instrument or vocal part, or -1
	inline double midi_first_note_seconds(const midi_file& midi)
	{
		std::uint32_t first = UINT32_MAX;

		for (const midi_track& track : midi.tracks)
		{
			const std::string_view name = track.name();

			for (const midi_event& e : track.events)
			{
				if ((e.status & 0xF0) == 0x90 && e.data.size() == 2 && e.data[1] && detail::is_playable_note(name, e.data[0]))
				{
					first = std::min(first, e.tick);
					break; // events are in tick order
				}
			}
		}

		return first == UINT32_MAX ? -1 : detail::tick_seconds(detail::midi_tempos(midi), midi.division, first);
	}

	// What the layer needs from a notes.mid that it may serve unchanged: each track's name (the first
	// name event in it, "" for none), the drum layout (as midi_drum_mix) and the first note's time (as
	// midi_first_note_seconds). Read straight from the bytes, without building the events, under the
	// same rules as parse_midi, which it fails on exactly when parse_midi does.
	struct midi_summary
	{
		std::uint16_t division = 480;
		std::vector<std::string> names;
		int drum_mix = -1;
		double first_note_seconds = -1;
		bool drums_lane5 = false; // PART DRUMS has a note on lane 5 (65, 77, 89 or 101)
		bool drums_lane5_first = false; // ...and the first comes before any tom marker (110-112): YARG then calls it 5-lane
		bool missing_difficulty = false; // PART GUITAR, BASS, KEYS or DRUMS has notes on some difficulties, not all
		bool clone_hero_guitar = false;  // PART GUITAR, BASS or KEYS has taps (note 104), ENHANCED_OPENS or Phase Shift sysex
	};

	namespace detail
	{
		inline bool is_five_fret_part(std::string_view name)
		{
			return name == "PART GUITAR" || name == "PART BASS" || name == "PART KEYS";
		}

		// A Phase Shift phrase sysex, as YARG reads one (YARG.Core PhaseShiftSysEx.cs): the event's data is
		// "PS\0", type 0 (phrase), difficulty (0 Easy to 3 Expert, 0xFF all), code (1 open notes, 4 taps
		// on five-fret parts), value (1 start, 0 end), F7
		struct ps_phrase
		{
			std::uint8_t difficulty = 0;
			std::uint8_t code = 0;
			bool start = false;
		};

		inline std::optional<ps_phrase> read_ps_sysex(const std::uint8_t* data, std::size_t size)
		{
			if (size != 8 || data[0] != 'P' || data[1] != 'S' || data[2] != 0 || data[3] != 0 || data[7] != 0xF7 || data[6] > 1)
			{
				return std::nullopt;
			}

			return ps_phrase{data[4], data[5], data[6] == 1};
		}

		inline bool is_enhanced_opens(std::string_view text)
		{
			return text == "ENHANCED_OPENS" || text == "[ENHANCED_OPENS]";
		}
	}

	// Whether a part has notes on some of its four difficulties but not all, from which of its pitches
	// have a note-on with a velocity
	inline bool part_misses_difficulty(std::string_view name, const std::array<bool, 128>& played)
	{
		if (name != "PART GUITAR" && name != "PART BASS" && name != "PART KEYS" && name != "PART DRUMS")
		{
			return false;
		}

		int count = 0;

		for (const int base : {60, 72, 84, 96})
		{
			count += played[base] || played[base + 1] || played[base + 2] || played[base + 3] || played[base + 4];
		}

		return count > 0 && count < 4;
	}

	inline bool summarize_midi(const std::uint8_t* p, std::size_t size, midi_summary& out, std::string* error = nullptr)
	{
		const auto fail = [&](const char* why)
		{
			if (error)
			{
				*error = why;
			}

			return false;
		};

		const auto be32 = [&](std::size_t at) { return std::uint32_t{p[at]} << 24 | std::uint32_t{p[at + 1]} << 16 | std::uint32_t{p[at + 2]} << 8 | p[at + 3]; };

		if (size < 14 || std::memcmp(p, "MThd", 4) != 0 || be32(4) < 6)
		{
			return fail("no MThd header");
		}

		out = {};
		const std::uint16_t format = static_cast<std::uint16_t>(p[8] << 8 | p[9]);
		const std::uint16_t division = static_cast<std::uint16_t>(p[12] << 8 | p[13]);
		out.division = division;

		if (format > 1 || division == 0 || division & 0x8000)
		{
			return fail("not a format 0/1 file with ticks per beat");
		}

		std::vector<std::pair<std::uint32_t, std::uint32_t>> tempos;
		std::uint32_t first = UINT32_MAX;

		for (std::size_t pos = 8 + std::size_t{be32(4)}; pos + 8 <= size;)
		{
			const std::size_t length = be32(pos + 4);
			const std::size_t body = pos + 8;

			if (body + length > size)
			{
				return fail("track runs past the end of the file");
			}

			pos = body + length;

			if (std::memcmp(p + body - 8, "MTrk", 4) != 0)
			{
				continue;
			}

			const std::size_t end = body + length;
			std::size_t i = body;
			std::uint32_t tick = 0;
			std::uint8_t running = 0;
			bool named = false;
			bool clone_hero_marks = false; // a Phase Shift open or tap sysex, or ENHANCED_OPENS
			bool tom_marker_seen = false;  // a 110-112 event before the first lane-5 note
			bool lane5_seen = false;
			bool lane5_first = false;
			std::string name;
			int mix = -1;
			std::array<std::uint32_t, 128> earliest; // first note-on with a velocity, per pitch
			earliest.fill(UINT32_MAX);

			const auto vlq = [&](std::uint32_t& value)
			{
				value = 0;

				for (int n = 0; n < 4; n++)
				{
					if (i >= end)
					{
						return false;
					}

					const std::uint8_t b = p[i++];
					value = value << 7 | (b & 0x7F);

					if (!(b & 0x80))
					{
						return true;
					}
				}

				return false;
			};

			while (i < end)
			{
				std::uint32_t delta = 0;

				if (!vlq(delta) || i >= end)
				{
					return fail("bad delta time");
				}

				tick += delta;
				const std::uint8_t b = p[i];

				if (b == 0xFF || b == 0xF0 || b == 0xF7)
				{
					i++;
					std::uint8_t type = 0;

					if (b == 0xFF)
					{
						if (i >= end)
						{
							return fail("truncated meta event");
						}

						type = p[i++];
					}

					std::uint32_t data_length = 0;

					if (!vlq(data_length) || i + data_length > end)
					{
						return fail("truncated meta or sysex event");
					}

					const std::string_view text(reinterpret_cast<const char*>(p + i), data_length);
					i += data_length;

					if (b == 0xF0)
					{
						if (const auto ps = detail::read_ps_sysex(p + i - data_length, data_length); ps && (ps->code == 1 || ps->code == 4))
						{
							clone_hero_marks = true;
						}
					}

					if (b != 0xFF)
					{
						continue;
					}

					if (type >= 0x01 && type <= 0x07 && type != 0x03 && detail::is_enhanced_opens(text))
					{
						clone_hero_marks = true;
					}

					if (type == 0x03 && !named)
					{
						name = text;
						named = true;
					}
					else if (type == 0x51 && data_length == 3)
					{
						tempos.emplace_back(tick, std::uint32_t{p[i - 3]} << 16 | std::uint32_t{p[i - 2]} << 8 | p[i - 1]);
					}
					else if (type == 0x01 && mix < 0 && text.size() >= 13 && text.substr(0, 5) == "[mix " && text[6] == ' ' && text.substr(7, 5) == "drums" && text[12] >= '0' && text[12] <= '4')
					{
						mix = text[12] - '0';
					}
					else if (type == 0x2F)
					{
						break;
					}

					continue;
				}

				if (b & 0x80)
				{
					running = b;
					i++;
				}
				else if (!running)
				{
					return fail("data byte with no running status");
				}

				const std::size_t count = (running & 0xF0) == 0xC0 || (running & 0xF0) == 0xD0 ? 1 : 2;

				if (running >= 0xF0 || i + count > end)
				{
					return fail("bad channel event");
				}

				if ((running & 0xF0) == 0x90 && p[i + 1] && (p[i] & 0x7F) == p[i])
				{
					earliest[p[i]] = std::min(earliest[p[i]], tick);
				}

				if (((running & 0xF0) == 0x80 || (running & 0xF0) == 0x90) && !lane5_seen)
				{
					tom_marker_seen |= p[i] >= 110 && p[i] <= 112;

					if ((running & 0xF0) == 0x90 && p[i + 1] && (p[i] == 65 || p[i] == 77 || p[i] == 89 || p[i] == 101))
					{
						lane5_first = !tom_marker_seen;
						lane5_seen = true;
					}
				}

				i += count;
			}

			for (std::uint32_t pitch = 0; pitch < 128; pitch++)
			{
				if (earliest[pitch] < first && detail::is_playable_note(name, static_cast<std::uint8_t>(pitch)))
				{
					first = earliest[pitch];
				}
			}

			if (name == "PART DRUMS")
			{
				if (out.drum_mix < 0)
				{
					out.drum_mix = mix;
				}

				for (const std::uint32_t pitch : {65u, 77u, 89u, 101u})
				{
					out.drums_lane5 |= earliest[pitch] != UINT32_MAX;
				}

				out.drums_lane5_first |= lane5_first;
			}

			{
				std::array<bool, 128> played{};

				for (std::size_t pitch = 0; pitch < 128; pitch++)
				{
					played[pitch] = earliest[pitch] != UINT32_MAX;
				}

				out.missing_difficulty |= part_misses_difficulty(name, played);
			}

			out.clone_hero_guitar |= detail::is_five_fret_part(name) && (clone_hero_marks || earliest[104] != UINT32_MAX);
			out.names.push_back(std::move(name));
		}

		std::stable_sort(tempos.begin(), tempos.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		out.first_note_seconds = first == UINT32_MAX ? -1 : detail::tick_seconds(tempos, division, first);
		return true;
	}

	// The same summary of a MIDI already parsed
	inline midi_summary summarize_midi(const midi_file& midi)
	{
		midi_summary out;
		out.division = midi.division;

		for (const midi_track& track : midi.tracks)
		{
			out.names.emplace_back(track.name());
		}

		out.drum_mix = midi_drum_mix(midi);
		out.first_note_seconds = midi_first_note_seconds(midi);

		for (const midi_track& track : midi.tracks)
		{
			std::array<bool, 128> played{};

			for (const midi_event& e : track.events)
			{
				if ((e.status & 0xF0) == 0x90 && e.data.size() == 2 && e.data[1] && e.data[0] < 128)
				{
					played[e.data[0]] = true;
				}
			}

			out.drums_lane5 |= track.name() == "PART DRUMS" && (played[65] || played[77] || played[89] || played[101]);
			out.missing_difficulty |= part_misses_difficulty(track.name(), played);

			if (track.name() == "PART DRUMS")
			{
				bool marker = false;

				for (const midi_event& e : track.events)
				{
					if (((e.status & 0xF0) == 0x80 || (e.status & 0xF0) == 0x90) && e.data.size() == 2)
					{
						marker |= e.data[0] >= 110 && e.data[0] <= 112;

						if ((e.status & 0xF0) == 0x90 && e.data[1] && (e.data[0] == 65 || e.data[0] == 77 || e.data[0] == 89 || e.data[0] == 101))
						{
							out.drums_lane5_first |= !marker;
							break;
						}
					}
				}
			}

			if (detail::is_five_fret_part(track.name()))
			{
				bool marks = played[104];

				for (const midi_event& e : track.events)
				{
					if (e.status == 0xF0)
					{
						const auto ps = detail::read_ps_sysex(e.data.data(), e.data.size());
						marks |= ps && (ps->code == 1 || ps->code == 4);
					}
					else if (e.status == 0xFF && e.meta_type >= 0x01 && e.meta_type <= 0x07 && e.meta_type != 0x03)
					{
						marks |= detail::is_enhanced_opens(std::string_view(reinterpret_cast<const char*>(e.data.data()), e.data.size()));
					}
				}

				out.clone_hero_guitar |= marks;
			}
		}

		return out;
	}

	// Whole seconds of lead-in that put the first note at least 2.6 s in. This is Onyx's rule for its
	// Rock Band builds (RB3CH.hs: "magma says 2.45s but even 2.571 can cause problems on non-bns expert!",
	// relayed, not tested here); every measured custom starts at 2.669 s or later.
	inline std::uint32_t lead_in_seconds(double first_note_seconds)
	{
		return first_note_seconds < 0 ? 0 : static_cast<std::uint32_t>(std::max(0.0, std::ceil(2.6 - first_note_seconds)));
	}

	// Puts `seconds` of lead-in at 120 BPM before everything in the file: a measure of 2 beats per
	// second, then the song's own tempo map and events unchanged, and beats for the BEAT track in it.
	// The audio has to start with the same silence.
	// song.ini's `delay`, as YARG reads it (YARG.Core SongMetadata.cs: `delay` in ms when set and not
	// 0, else `delay_seconds`), puts the chart that far behind the audio: song time is the audio
	// position less the delay (SongEntry.cs). Rock Band has no such offset, so the audio moves instead:
	// it starts `audio_delay_ms(lead_in, delay)` into the song while the notes keep their lead-in. A
	// positive delay needs that many ms of room before the audio, so it sets a minimum lead-in, and
	// the audio is never cut.
	inline std::uint32_t delay_lead_in(std::int64_t delay_ms)
	{
		return delay_ms > 0 ? static_cast<std::uint32_t>((delay_ms + 999) / 1000) : 0;
	}

	// songs.dta's preview window, in ms of the song, from song.ini's as YARG reads them (YARG.Core
	// SongMetadata.cs: a `preview` pair, else preview_start_time or preview_start_seconds and
	// preview_end_time or preview_end_seconds). Positions are in the audio, so they move with it
	// (`audio_delay` ms in). No start, or a negative one, takes `default_start`; no end, or one not
	// after the start, gives Rock Band's usual 30 s.
	inline std::pair<std::int64_t, std::int64_t> preview_window(std::int64_t start, std::int64_t end, std::int64_t default_start, std::int64_t audio_delay)
	{
		const std::int64_t from = start >= 0 ? start : std::max<std::int64_t>(0, default_start);
		const std::int64_t to = end > from ? end : from + 30000;
		return {from + audio_delay, to + audio_delay};
	}

	inline std::uint32_t audio_delay_ms(std::uint32_t lead_in_seconds_, std::int64_t delay_ms)
	{
		return static_cast<std::uint32_t>(std::max<std::int64_t>(0, std::int64_t{lead_in_seconds_} * 1000 - delay_ms));
	}

	inline void pad_midi_start(midi_file& midi, std::uint32_t seconds)
	{
		if (!seconds || midi.tracks.empty())
		{
			return;
		}

		const std::uint32_t beats = 2 * seconds;
		const std::uint32_t pad = beats * midi.division;

		for (midi_track& track : midi.tracks)
		{
			const bool is_beat = track.name() == "BEAT";
			std::vector<midi_event> events;

			for (midi_event& e : track.events)
			{
				// The track name stays at the start
				if (!(e.status == 0xFF && e.meta_type == 0x03 && e.tick == 0))
				{
					e.tick += pad;
				}
			}

			if (is_beat)
			{
				const std::uint32_t length = std::min<std::uint32_t>(midi.division / 4, midi.division / 2);

				for (std::uint32_t b = 0; b < beats; b++)
				{
					midi_event on;
					on.tick = b * midi.division;
					on.status = 0x90;
					on.data = {static_cast<std::uint8_t>(b == 0 ? 12 : 13), 96};
					midi_event off = on;
					off.tick += length;
					off.status = 0x80;
					off.data[1] = 0;
					events.push_back(std::move(on));
					events.push_back(std::move(off));
				}
			}

			if (&track == &midi.tracks.front())
			{
				midi_event tempo;
				tempo.status = 0xFF;
				tempo.meta_type = 0x51;
				tempo.data = {0x07, 0xA1, 0x20}; // 500000 microseconds per beat
				midi_event signature;
				signature.status = 0xFF;
				signature.meta_type = 0x58;
				signature.data = {static_cast<std::uint8_t>(beats), 2, 24, 8};
				events.push_back(std::move(tempo));
				events.push_back(std::move(signature));

				// The song's own first tempo and signature were at tick 0; restate them where it now starts
				bool has_tempo = false, has_signature = false;

				for (const midi_event& e : track.events)
				{
					has_tempo |= e.status == 0xFF && e.meta_type == 0x51 && e.tick == pad;
					has_signature |= e.status == 0xFF && e.meta_type == 0x58 && e.tick == pad;
				}

				if (!has_tempo)
				{
					midi_event t;
					t.tick = pad;
					t.status = 0xFF;
					t.meta_type = 0x51;
					t.data = {0x07, 0xA1, 0x20}; // the MIDI default, 120 BPM
					events.push_back(std::move(t));
				}

				if (!has_signature)
				{
					midi_event t;
					t.tick = pad;
					t.status = 0xFF;
					t.meta_type = 0x58;
					t.data = {4, 2, 24, 8}; // the MIDI default, 4/4
					events.push_back(std::move(t));
				}
			}

			// Merge: the name first, then the new events, then the shifted ones, all in tick order
			std::vector<midi_event> merged;
			merged.reserve(track.events.size() + events.size());

			for (midi_event& e : track.events)
			{
				if (e.status == 0xFF && e.meta_type == 0x03 && e.tick == 0)
				{
					merged.push_back(std::move(e));
					e.status = 0;
				}
			}

			for (midi_event& e : events)
			{
				merged.push_back(std::move(e));
			}

			for (midi_event& e : track.events)
			{
				if (e.status)
				{
					merged.push_back(std::move(e));
				}
			}

			std::stable_sort(merged.begin(), merged.end(), [](const midi_event& a, const midi_event& b) { return a.tick < b.tick; });
			track.events = std::move(merged);
		}
	}

	struct drum_stem
	{
		std::string_view stem;
		std::uint32_t channels;
	};

	// The stems a drum layout takes, in channel order, with their channel counts: the kit (0); kick,
	// snare and kit with the kick and snare mono (1), the kick mono (2) or all stereo (3); kick mono and
	// kit (4). The counts of 0, 2 and 3 are those in the measured customs' songs.dta; all five layouts
	// have exactly these stems, with these channel counts, in 278 library songs exported from Rock Band.
	inline std::vector<drum_stem> drum_mix_stems(int mix)
	{
		switch (mix)
		{
		case 0: return {{"drums", 2}};
		case 1: return {{"drums_1", 1}, {"drums_2", 1}, {"drums_3", 2}};
		case 2: return {{"drums_1", 1}, {"drums_2", 2}, {"drums_3", 2}};
		case 3: return {{"drums_1", 2}, {"drums_2", 2}, {"drums_3", 2}};
		case 4: return {{"drums_1", 1}, {"drums_2", 2}};
		default: return {};
		}
	}

	// Channels a drum layout gives the drum part, or -1 for no layout
	inline int drum_mix_channels(int mix)
	{
		int channels = 0;

		for (const drum_stem& s : drum_mix_stems(mix))
		{
			channels += static_cast<int>(s.channels);
		}

		return mix >= 0 && mix <= 4 ? channels : -1;
	}

	// ---- Preparing a song folder's notes.mid ----

	// song.ini's multiplier_note = 103 marks Guitar Hero's layout, where star power phrases are note 103.
	// YARG (YARG.Core, MIT, read for behaviour: SongEntry.IniBase.cs takes multiplier_note 103 for a
	// MIDI, anything else as 116; MidReader.ProcessLists.cs then reads star power from 103 in every part
	// but PART ELITE_DRUMS and drops that part's solos, which 103 marks otherwise) plays them as star
	// power. Rock Band reads overdrive from 116 and solos from 103, so in each of those parts the 116
	// notes go and the 103 notes move to 116. VENUE is left alone (103 there is a post-processing look).
	// Returns how many notes moved.
	inline std::size_t move_legacy_star_power(midi_file& midi)
	{
		static constexpr std::string_view parts[] = {"PART GUITAR", "PART GUITAR COOP", "PART BASS", "PART RHYTHM", "PART KEYS", "PART REAL_GUITAR",
			"PART REAL_GUITAR_22", "PART REAL_BASS", "PART REAL_BASS_22", "PART DRUMS", "PART DRUM", "PART REAL_DRUMS_PS", "PART GUITAR GHL",
			"PART BASS GHL", "PART RHYTHM GHL", "PART GUITAR COOP GHL", "PART KEYS GHL", "PART VOCALS", "HARM1", "HARM2", "HARM3", "PART HARM1",
			"PART HARM2", "PART HARM3", "PART REAL_KEYS_X", "PART REAL_KEYS_H", "PART REAL_KEYS_M", "PART REAL_KEYS_E"};
		std::size_t moved = 0;

		for (midi_track& track : midi.tracks)
		{
			if (std::find(std::begin(parts), std::end(parts), track.name()) == std::end(parts))
			{
				continue;
			}

			const auto is_note = [](const midi_event& e, std::uint8_t pitch)
			{
				const int hi = e.status & 0xF0;
				return (hi == 0x80 || hi == 0x90) && e.data.size() == 2 && e.data[0] == pitch;
			};

			std::erase_if(track.events, [&](const midi_event& e) { return is_note(e, 116); });

			for (midi_event& e : track.events)
			{
				if (is_note(e, 103))
				{
					e.data[0] = 116;
					moved += (e.status & 0xF0) == 0x90 && e.data[1];
				}
			}
		}

		return moved;
	}

	// For a notes.mid without a BEAT or EVENTS track (Rock Band needs both; files from other tools can
	// lack them), adds the missing one(s) and returns what was added, for the log.
	// - BEAT: from the time signatures as the chart converter writes it, `numerator` beats of
	//   4/2^denominator quarter notes per measure, 12 on the first and 13 on the rest. Measured against
	//   the official BEAT of 282 official charts: identical on 220; the rest are authored at double time,
	//   which the signatures do not show.
	// - EVENTS: as the chart converter writes them: [crowd_normal] and [music_start] at the measure of the
	//   first playable note, [music_end] at the measure after the last one ends, the ten 10% practice
	//   sections Rock Band has names for, and [end] at the last beat at or before the end of the audio
	//   (never before [music_end]). Official charts put [music_start] a median 3 beats after their first
	//   gem (257 of 281), so a gem at or after it is safe either way.
	inline std::vector<std::string> add_missing_structure(midi_file& midi, double audio_seconds)
	{
		std::vector<std::string> added;
		bool has_beat = false, has_events = false;
		std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> signatures; // tick -> numerator, denominator exponent
		std::uint32_t first = UINT32_MAX, last_end = 0;

		for (const midi_track& track : midi.tracks)
		{
			const std::string_view name = track.name();
			has_beat |= name == "BEAT";
			has_events |= name == "EVENTS";
			std::map<int, std::uint32_t> open;

			for (const midi_event& e : track.events)
			{
				if (e.status == 0xFF && e.meta_type == 0x58 && e.data.size() >= 2 && e.data[0] && e.data[1] <= 6)
				{
					signatures[e.tick] = {e.data[0], e.data[1]};
				}

				const int hi = e.status & 0xF0;

				if ((hi == 0x90 || hi == 0x80) && e.data.size() == 2 && detail::is_playable_note(name, e.data[0]))
				{
					if (hi == 0x90 && e.data[1])
					{
						first = std::min(first, e.tick);
						open[e.data[0]] = e.tick;
					}
					else if (open.erase(e.data[0]))
					{
						last_end = std::max(last_end, e.tick);
					}
				}
			}
		}

		if ((has_beat && has_events) || first == UINT32_MAX)
		{
			return added;
		}

		if (!signatures.contains(0))
		{
			signatures[0] = {4, 2};
		}

		// Measure starts up to `limit`: a signature change inside a measure starts a new one there
		const std::uint32_t division = midi.division;
		const auto measures = [&](std::uint32_t limit)
		{
			std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> out; // start, beats, beat length

			for (auto it = signatures.begin(); it != signatures.end(); ++it)
			{
				const std::uint32_t beat = std::max<std::uint32_t>(1, division * 4 >> it->second.second);
				const std::uint32_t until = std::next(it) == signatures.end() ? limit + 1 : std::min(limit + 1, std::next(it)->first);

				for (std::uint32_t at = it->first; at < until; at += it->second.first * beat)
				{
					out.emplace_back(at, it->second.first, beat);
				}
			}

			return out;
		};

		const auto tempos = detail::midi_tempos(midi);
		const auto measure_of = [&](std::uint32_t tick)
		{
			std::uint32_t start = 0;

			for (const auto& [at, beats, beat] : measures(tick))
			{
				if (at <= tick)
				{
					start = at;
				}
			}

			return start;
		};

		const std::uint32_t music_start = measure_of(first);
		std::uint32_t music_end = last_end;

		for (const auto& [at, beats, beat] : measures(last_end + division * 8))
		{
			if (at > last_end)
			{
				music_end = at;
				break;
			}
		}

		// [end]: the last beat at or before the end of the audio, not before music_end
		std::uint32_t end = music_end;

		if (audio_seconds > 0)
		{
			const std::uint32_t horizon = music_end + division * 4 * 600;

			for (const auto& [at, beats, beat] : measures(horizon))
			{
				for (std::uint32_t b = 0; b < beats; b++)
				{
					const std::uint32_t tick = at + b * beat;

					if (tick > music_end && detail::tick_seconds(tempos, division, tick) <= audio_seconds)
					{
						end = std::max(end, tick);
					}
				}

				if (detail::tick_seconds(tempos, division, at) > audio_seconds)
				{
					break;
				}
			}
		}

		const auto text = [](midi_track& t, std::uint32_t tick, std::string_view s, std::uint8_t type = 0x01)
		{
			midi_event& e = t.events.emplace_back();
			e.tick = tick;
			e.status = 0xFF;
			e.meta_type = type;
			e.data.assign(s.begin(), s.end());
		};

		if (!has_events)
		{
			midi_track events;
			text(events, 0, "EVENTS", 0x03);
			text(events, music_start, "[crowd_normal]");
			text(events, music_start, "[music_start]");
			const double length = detail::tick_seconds(tempos, division, end);
			std::uint32_t previous = UINT32_MAX;

			for (int k = 0; k < 10; k++)
			{
				std::uint32_t at = 0;

				for (const auto& [start, beats, beat] : measures(end))
				{
					if (start < end && detail::tick_seconds(tempos, division, start) <= length * k / 10)
					{
						at = start;
					}
				}

				if (at != previous)
				{
					text(events, at, "[prc_ugc_section_10_" + std::to_string(k * 10) + "]");
					previous = at;
				}
			}

			text(events, music_end, "[music_end]");
			text(events, end, "[end]");
			std::stable_sort(events.events.begin() + 1, events.events.end(), [](const midi_event& a, const midi_event& b) { return a.tick < b.tick; });
			midi.tracks.push_back(std::move(events));
			added.emplace_back("EVENTS");
		}

		if (!has_beat)
		{
			midi_track beat_track;
			text(beat_track, 0, "BEAT", 0x03);
			std::vector<std::pair<std::uint32_t, std::uint8_t>> beats;

			for (const auto& [at, count, beat] : measures(end))
			{
				for (std::uint32_t b = 0; b < count; b++)
				{
					if (at + b * beat < end)
					{
						beats.emplace_back(at + b * beat, b == 0 ? 12 : 13);
					}
				}
			}

			for (std::size_t i = 0; i < beats.size(); i++)
			{
				const std::uint32_t next = i + 1 < beats.size() ? beats[i + 1].first : beats[i].first + division;
				midi_event& on = beat_track.events.emplace_back();
				on.tick = beats[i].first;
				on.status = 0x90;
				on.data = {beats[i].second, 96};
				midi_event& off = beat_track.events.emplace_back();
				off.tick = beats[i].first + std::max<std::uint32_t>(1, std::min<std::uint32_t>(division / 4, (next - beats[i].first) / 2));
				off.status = 0x80;
				off.data = {beats[i].second, 0};
			}

			std::stable_sort(beat_track.events.begin() + 1, beat_track.events.end(), [](const midi_event& a, const midi_event& b) { return a.tick < b.tick; });
			midi.tracks.push_back(std::move(beat_track));
			added.emplace_back("BEAT");
		}

		return added;
	}

	// What the layer does to a song folder's notes.mid before serving it, in one place so it can be tested
	// outside the emulator. `summary` is summarize_midi of `bytes`; `drum_layout` is the drum layout the
	// stems need, or -1 to keep the file's. The file is parsed and rewritten only when something has to
	// change: a resolution other than 480, a missing BEAT / EVENTS (made by add_missing_structure), another
	// drum layout, a missing VENUE, or a first note under 2.6 s in (the lead-in). Otherwise `data` stays
	// empty and the file is served byte for byte.
	// 5-lane drums (Clone Hero's layout, from Guitar Hero: kick, red, yellow, blue, orange, green, with
	// green on note 101 for Expert and 89, 77, 65 below) become Rock Band's pro drums by the table YARG
	// plays them with on a 4-lane kit (YARG.Core, MIT, read for behaviour: MoonSongLoader.Drums.cs,
	// GetFourLaneFromFiveLane) and the chart converter here uses: red stays, yellow is the yellow cymbal,
	// blue the blue tom, orange the green cymbal and green the green tom. An orange beside a green goes to
	// the blue cymbal, unless a blue shares that instant too; then the green is dropped. 5-lane files have
	// no tom markers (YARG ignores 110-112 in them), so any there go, and each tom gets one, kept short of
	// that lane's next note. One marker serves every difficulty, so where one difficulty has a tom and
	// another a cymbal on the same lane at the same tick, the tom wins (counted as a conflict).
	struct five_lane_result
	{
		bool mapped = false;       // there was a PART DRUMS
		std::size_t moved = 0;     // oranges moved to the blue cymbal
		std::size_t dropped = 0;   // greens dropped
		std::size_t conflicts = 0; // ticks where a tom marker overrules another difficulty's cymbal
	};

	inline five_lane_result map_five_lane_drums(midi_file& midi)
	{
		five_lane_result result;
		static constexpr std::uint8_t bases[4] = {60, 72, 84, 96};
		constexpr std::uint32_t marker_length = 60;

		for (midi_track& track : midi.tracks)
		{
			if (track.name() != "PART DRUMS")
			{
				continue;
			}

			result.mapped = true;

			// Lane of a pitch on the 5-lane grid: 3 blue, 4 orange, 5 green (others stay as they are)
			const auto lane_of = [](std::uint8_t pitch) -> std::pair<int, int>
			{
				for (int d = 0; d < 4; d++)
				{
					if (pitch >= bases[d] + 3 && pitch <= bases[d] + 5)
					{
						return {d, pitch - bases[d]};
					}
				}

				return {-1, 0};
			};

			struct played
			{
				std::uint32_t length = 0;
				std::uint8_t velocity = 100;
				std::uint8_t channel = 0;
			};

			// Per difficulty: tick -> lanes 3..5
			std::map<std::uint32_t, std::array<std::optional<played>, 3>> hits[4];
			std::map<std::pair<std::uint8_t, std::uint8_t>, std::vector<std::uint32_t>> open; // (channel, pitch) -> ticks of its open note-ons
			std::vector<midi_event> kept;
			midi_event end_of_track;
			bool has_end = false;

			for (midi_event& e : track.events)
			{
				if (e.status == 0xFF && e.meta_type == 0x2F)
				{
					end_of_track = std::move(e);
					has_end = true;
					continue;
				}

				const int hi = e.status & 0xF0;
				const bool note = (hi == 0x80 || hi == 0x90) && e.data.size() == 2;

				if (note && e.data[0] >= 110 && e.data[0] <= 112)
				{
					continue;
				}

				const auto [d, lane] = note ? lane_of(e.data[0]) : std::pair<int, int>{-1, 0};

				if (d < 0)
				{
					kept.push_back(std::move(e));
					continue;
				}

				const std::uint8_t channel = e.status & 0x0F;

				if (hi == 0x90 && e.data[1])
				{
					hits[d][e.tick][lane - 3] = played{marker_length, e.data[1], channel};
					open[{channel, e.data[0]}].push_back(e.tick);
				}
				else if (auto& list = open[{channel, e.data[0]}]; !list.empty())
				{
					const std::uint32_t at = list.front();
					list.erase(list.begin());

					if (auto& hit = hits[d][at][lane - 3])
					{
						hit->length = std::max<std::uint32_t>(1, e.tick - at);
					}
				}
			}

			std::map<std::uint32_t, int> kinds[2];        // blue, green: tick -> 1 tom | 2 cymbal
			std::map<std::uint32_t, bool> lane_ticks[2];  // every blue and green note, to keep markers short of the next
			std::map<std::uint8_t, std::map<std::uint32_t, played>> notes; // pitch -> tick -> note

			for (int d = 0; d < 4; d++)
			{
				for (const auto& [tick, lanes] : hits[d])
				{
					const auto& [blue, orange, green] = lanes;
					bool lane4_used = false;

					if (blue)
					{
						notes[static_cast<std::uint8_t>(bases[d] + 3)][tick] = *blue;
						kinds[0][tick] |= 1;
						lane_ticks[0][tick] = true;
					}

					if (orange)
					{
						const int to = green && !blue ? 3 : 4;
						notes[static_cast<std::uint8_t>(bases[d] + to)][tick] = *orange;
						kinds[to - 3][tick] |= 2;
						lane_ticks[to - 3][tick] = true;
						lane4_used = to == 4;
						result.moved += to == 3;
					}

					if (green)
					{
						if (!lane4_used)
						{
							notes[static_cast<std::uint8_t>(bases[d] + 4)][tick] = *green;
							kinds[1][tick] |= 1;
							lane_ticks[1][tick] = true;
						}
						else
						{
							result.dropped++;
						}
					}
				}
			}

			for (int i = 0; i < 2; i++)
			{
				for (const auto& [tick, kind] : kinds[i])
				{
					if (!(kind & 1))
					{
						continue;
					}

					result.conflicts += kind == 3;
					const auto next = lane_ticks[i].upper_bound(tick);
					notes[static_cast<std::uint8_t>(111 + i)][tick] = played{next == lane_ticks[i].end() ? marker_length : std::min(marker_length, next->first - tick), 100, 0};
				}
			}

			// Each note ends before the next on its pitch (an orange moved beside a blue could overlap it).
			// Added after the events kept, in tick order per pitch, then sorted by tick alone, so the kept
			// events keep their order and a note ending where its pitch starts again is closed first.
			for (const auto& [pitch, list] : notes)
			{
				for (auto it = list.begin(); it != list.end(); ++it)
				{
					const auto next = std::next(it);
					const std::uint32_t length = std::max<std::uint32_t>(1, next == list.end() ? it->second.length : std::min(it->second.length, next->first - it->first));
					midi_event on;
					on.tick = it->first;
					on.status = static_cast<std::uint8_t>(0x90 | it->second.channel);
					on.data = {pitch, it->second.velocity};
					midi_event off = on;
					off.tick = it->first + length;
					off.status = static_cast<std::uint8_t>(0x80 | it->second.channel);
					off.data[1] = 0;
					kept.push_back(std::move(on));
					kept.push_back(std::move(off));
				}
			}

			const bool named = !kept.empty() && kept.front().status == 0xFF && kept.front().meta_type == 0x03 && kept.front().tick == 0;
			std::stable_sort(kept.begin() + (named ? 1 : 0), kept.end(), [](const midi_event& x, const midi_event& y) { return x.tick < y.tick; });

			if (has_end)
			{
				end_of_track.tick = std::max(end_of_track.tick, kept.empty() ? 0u : kept.back().tick);
				kept.push_back(std::move(end_of_track));
			}

			track.events = std::move(kept);
		}

		return result;
	}

	namespace detail
	{
		inline bool is_note_event(const midi_event& e)
		{
			return ((e.status & 0xF0) == 0x80 || (e.status & 0xF0) == 0x90) && e.data.size() == 2;
		}

		using made_notes = std::map<std::uint8_t, std::map<std::uint32_t, std::uint32_t>>; // pitch -> tick -> length

		// Takes out of a part the events `drop` names and puts in the notes made, each ending before the next
		// on its pitch; sorted by tick alone, so everything else keeps its order, with the track's name first
		// and its end last
		inline void replace_part_notes(midi_track& track, const std::function<bool(const midi_event&)>& drop, const made_notes& made)
		{
			std::vector<midi_event> kept;
			midi_event end_of_track;
			bool has_end = false;

			for (midi_event& e : track.events)
			{
				if (e.status == 0xFF && e.meta_type == 0x2F)
				{
					end_of_track = std::move(e);
					has_end = true;
				}
				else if (!drop(e))
				{
					kept.push_back(std::move(e));
				}
			}

			for (const auto& [pitch, list] : made)
			{
				for (auto it = list.begin(); it != list.end(); ++it)
				{
					const auto next = std::next(it);
					const std::uint32_t length = std::max<std::uint32_t>(1, next == list.end() ? it->second : std::min(it->second, next->first - it->first));
					midi_event on;
					on.tick = it->first;
					on.status = 0x90;
					on.data = {pitch, 100};
					midi_event off = on;
					off.tick = it->first + length;
					off.status = 0x80;
					off.data[1] = 0;
					kept.push_back(std::move(on));
					kept.push_back(std::move(off));
				}
			}

			const bool named = !kept.empty() && kept.front().status == 0xFF && kept.front().meta_type == 0x03 && kept.front().tick == 0;
			std::stable_sort(kept.begin() + (named ? 1 : 0), kept.end(), [](const midi_event& x, const midi_event& y) { return x.tick < y.tick; });

			if (has_end)
			{
				end_of_track.tick = std::max(end_of_track.tick, kept.empty() ? 0u : kept.back().tick);
				kept.push_back(std::move(end_of_track));
			}

			track.events = std::move(kept);
		}
	}

	// Lane-5 notes (65, 77, 89, 101) in a PART DRUMS that is not 5-lane, as YARG reads them in pro drums
	// (MoonChart.cs, ResolveProDrumsGreenNotes; MoonSongLoader.Drums.cs, MIT, read for behaviour): one on
	// the tick of a green (lane 4) becomes a blue tom whatever the blue markers say, or is dropped when the
	// tick has a blue too; any other is a green tom (YARG's lane-5 pad is never a cymbal). YARG resolves
	// only once a tom marker covers a note; without one it keeps both on a green's tick, a green cymbal and
	// a green tom, which Rock Band cannot show at once, so the same rule decides there. Each tom made gets a
	// tom marker where none covers it yet, kept short of that lane's next note and of the next marker; one
	// marker serves every difficulty, so another difficulty's cymbal at that tick becomes a tom (counted).
	struct lane5_result
	{
		std::size_t green = 0;     // lane-5 notes made green toms
		std::size_t blue = 0;      // made blue toms
		std::size_t dropped = 0;   // dropped beside a green and a blue
		std::size_t conflicts = 0; // ticks where a new tom marker overrules another difficulty's cymbal
	};

	inline lane5_result resolve_drums_lane5(midi_file& midi)
	{
		static constexpr std::uint8_t bases[4]{96, 84, 72, 60};
		lane5_result result;

		for (midi_track& track : midi.tracks)
		{
			if (track.name() != "PART DRUMS")
			{
				continue;
			}

			// Notes per difficulty and lane (tick -> length), and the tom markers' spans
			std::map<std::uint32_t, std::uint32_t> lanes[4][6];
			std::vector<std::pair<std::uint32_t, std::uint32_t>> markers[3];
			std::map<std::uint8_t, std::vector<std::uint32_t>> open;

			const auto take = [&](std::uint8_t pitch, std::uint32_t at, std::uint32_t end)
			{
				if (pitch >= 110 && pitch <= 112)
				{
					markers[pitch - 110].emplace_back(at, end);
				}

				for (int d = 0; d < 4; d++)
				{
					if (pitch >= bases[d] && pitch <= bases[d] + 5)
					{
						auto& length = lanes[d][pitch - bases[d]][at];
						length = std::max(length, end - at);
					}
				}
			};

			for (const midi_event& e : track.events)
			{
				const int hi = e.status & 0xF0;

				if ((hi != 0x80 && hi != 0x90) || e.data.size() != 2)
				{
					continue;
				}

				if (hi == 0x90 && e.data[1])
				{
					open[e.data[0]].push_back(e.tick);
				}
				else if (auto& q = open[e.data[0]]; !q.empty())
				{
					take(e.data[0], q.front(), e.tick);
					q.erase(q.begin());
				}
			}

			for (const auto& [pitch, q] : open)
			{
				for (const std::uint32_t at : q)
				{
					take(pitch, at, at);
				}
			}

			const auto covered = [&](int lane, std::uint32_t at)
			{
				return std::any_of(markers[lane - 2].begin(), markers[lane - 2].end(), [&](const auto& m) { return m.first <= at && at < std::max(m.second, m.first + 1); });
			};

			detail::made_notes made;
			std::set<std::pair<int, std::uint32_t>> toms; // (lane, tick) that must be toms

			for (int d = 0; d < 4; d++)
			{
				for (const auto& [at, length] : lanes[d][5])
				{
					int to = 4;

					if (lanes[d][4].contains(at))
					{
						if (lanes[d][3].contains(at))
						{
							result.dropped++;
							continue;
						}

						to = 3;
					}

					// short of this difficulty's next note on that lane
					const auto next = lanes[d][to].upper_bound(at);
					const std::uint32_t room = next == lanes[d][to].end() ? length : std::min(length, next->first - at);
					made[static_cast<std::uint8_t>(bases[d] + to)][at] = std::max<std::uint32_t>(1, room);
					(to == 3 ? result.blue : result.green)++;
					toms.emplace(to, at);
				}
			}

			for (const auto& [lane, at] : toms)
			{
				if (covered(lane, at))
				{
					continue;
				}

				// Another difficulty's note on this lane at this tick was a cymbal (no marker covered it)
				bool cymbal = false;
				std::uint32_t next = at + 60;

				for (int d = 0; d < 4; d++)
				{
					const auto& here = lanes[d][lane];
					cymbal |= here.contains(at) && !made[static_cast<std::uint8_t>(bases[d] + lane)].contains(at);

					if (const auto it = here.upper_bound(at); it != here.end())
					{
						next = std::min(next, it->first);
					}

					for (const auto& [t, l] : made[static_cast<std::uint8_t>(bases[d] + lane)])
					{
						if (t > at)
						{
							next = std::min(next, t);
							break;
						}
					}
				}

				for (const auto& m : markers[lane - 2])
				{
					if (m.first > at)
					{
						next = std::min(next, m.first);
					}
				}

				result.conflicts += cymbal;
				made[static_cast<std::uint8_t>(110 + lane - 2)][at] = std::max<std::uint32_t>(1, next - at);
			}

			// The new markers join the old ones on their pitches, so those go out and back in unchanged
			for (int m = 0; m < 3; m++)
			{
				if (made.contains(static_cast<std::uint8_t>(110 + m)))
				{
					for (const auto& [a, e] : markers[m])
					{
						made[static_cast<std::uint8_t>(110 + m)].emplace(a, std::max<std::uint32_t>(1, e - a));
					}
				}
			}

			// Likewise the notes already on the lanes notes moved to
			for (int d = 0; d < 4; d++)
			{
				for (const int lane : {3, 4})
				{
					const auto pitch = static_cast<std::uint8_t>(bases[d] + lane);

					if (made.contains(pitch))
					{
						for (const auto& [a, l] : lanes[d][lane])
						{
							made[pitch].emplace(a, std::max<std::uint32_t>(1, l));
						}
					}
				}
			}

			detail::replace_part_notes(track, [&](const midi_event& e)
			{
				if (!detail::is_note_event(e))
				{
					return false;
				}

				const std::uint8_t pitch = e.data[0];
				return pitch == 65 || pitch == 77 || pitch == 89 || pitch == 101 || made.contains(pitch);
			}, made);
		}

		return result;
	}

	struct prepared_midi
	{
		std::vector<std::uint8_t> data; // the MIDI to serve, or empty to serve the file itself
		std::uint32_t lead_in = 0;      // whole seconds of silence added before the song
		std::vector<std::string> log;   // one line per change, for the layer's log
		std::string skip;               // set when the song cannot be used, with the reason
	};

	struct prepare_options
	{
		int drum_layout = -1;            // the drum layout the stems need, or -1 to keep the file's
		double audio_seconds = 0;        // where the audio ends on the chart's clock, when known
		std::uint32_t min_lead_in = 0;   // raises the lead-in when a positive song.ini delay needs room (delay_lead_in)
		bool legacy_star_power = false;  // song.ini's multiplier_note is 103 (move_legacy_star_power)
		int five_lane = -1;              // song.ini's five_lane_drums: 1 or 0, or -1 when it is not set and lane 5 decides
		std::uint32_t hopo_threshold = 170; // songs.dta's, in 480ths of a beat: reads the HOPOs of a part being reduced
	};

	inline std::vector<std::string> fill_missing_difficulties(midi_file& midi, std::uint32_t hopo_threshold);
	inline std::vector<std::string> read_clone_hero_guitar(midi_file& midi, std::uint32_t hopo_threshold);

	inline prepared_midi prepare_notes_mid(const std::vector<std::uint8_t>& bytes, const midi_summary& summary, const prepare_options& options)
	{
		const int drum_layout = options.drum_layout;
		const double audio_seconds = options.audio_seconds;
		const std::uint32_t min_lead_in = options.min_lead_in;
		prepared_midi out;
		const auto has = [&](std::string_view name) { return std::find(summary.names.begin(), summary.names.end(), name) != summary.names.end(); };
		const bool structure_missing = !has("BEAT") || !has("EVENTS");
		const bool venue_missing = !has("VENUE");
		const double first_note = summary.first_note_seconds;
		const std::uint32_t note_lead_in = lead_in_seconds(first_note);
		out.lead_in = std::max(note_lead_in, min_lead_in);
		// As YARG decides it: song.ini's five_lane_drums when set, else whether a lane-5 note comes before any
		// tom marker in PART DRUMS (SongEntry.IniBase.cs and MidiDrumsPreparser.cs: a lane-5 note makes the
		// part 5-lane, a tom marker makes it pro, and the first of them decides)
		const bool five_lane = options.five_lane > 0 || (options.five_lane < 0 && summary.drums_lane5_first);

		if (summary.division == 480 && !structure_missing && drum_layout < 0 && !venue_missing && !out.lead_in && !options.legacy_star_power && !five_lane &&
			!summary.drums_lane5 && !summary.missing_difficulty && !summary.clone_hero_guitar)
		{
			return out;
		}

		midi_file midi;
		std::string error;

		if (!parse_midi(bytes.data(), bytes.size(), midi, &error))
		{
			out.skip = "notes.mid could not be read (" + error + ")";
			return out;
		}

		if (midi.division != 480)
		{
			out.log.push_back("notes.mid has " + std::to_string(midi.division) + " ticks per beat, rescaled to Rock Band's 480");
			rescale_midi(midi);
		}

		if (structure_missing)
		{
			const std::vector<std::string> added = add_missing_structure(midi, audio_seconds);

			if (added.size() != (has("BEAT") ? 0u : 1u) + (has("EVENTS") ? 0u : 1u))
			{
				out.skip = "notes.mid has no BEAT or EVENTS track, and no notes to build them from";
				return out;
			}

			out.log.push_back("notes.mid had no " + added.front() + (added.size() > 1 ? " or " + added.back() : std::string()) + ", so the layer made them from its time signatures and notes");
		}

		if (options.legacy_star_power)
		{
			if (const std::size_t moved = move_legacy_star_power(midi))
			{
				out.log.push_back("song.ini's multiplier_note is 103 (Guitar Hero's layout), so " + std::to_string(moved) +
					" star power phrase(s) moved from note 103 to Rock Band's 116, and the parts have no solos, as YARG reads them");
			}
		}

		if (summary.clone_hero_guitar)
		{
			for (const std::string& line : read_clone_hero_guitar(midi, options.hopo_threshold))
			{
				out.log.push_back(line);
			}
		}

		if (five_lane)
		{
			if (const five_lane_result mapped = map_five_lane_drums(midi); mapped.mapped)
			{
				out.log.push_back("PART DRUMS is 5-lane, mapped to Rock Band's pro drums as YARG plays it (orange to the green cymbal, " + std::to_string(mapped.moved) +
					" beside a green to the blue one); " + std::to_string(mapped.dropped) + " green(s) dropped, " + std::to_string(mapped.conflicts) + " tick(s) where a tom marker overrules a cymbal");
			}
		}
		else if (summary.drums_lane5)
		{
			if (const lane5_result r = resolve_drums_lane5(midi); r.green + r.blue + r.dropped)
			{
				out.log.push_back("PART DRUMS is pro drums with notes on lane 5, read as YARG reads them: " + std::to_string(r.green) + " green tom(s), " +
					std::to_string(r.blue) + " beside a green made blue toms, " + std::to_string(r.dropped) + " beside a green and a blue dropped, " +
					std::to_string(r.conflicts) + " tick(s) where a tom marker overrules a cymbal");
			}
		}

		if (summary.missing_difficulty)
		{
			for (const std::string& line : fill_missing_difficulties(midi, options.hopo_threshold))
			{
				out.log.push_back(line);
			}
		}

		if (drum_layout >= 0 && set_drum_mix(midi, drum_layout))
		{
			out.log.push_back("the drum stems fit no split of notes.mid's drum layout, so they play as one stereo kit and the MIDI now says drums" + std::to_string(drum_layout));
		}

		if (add_minimal_venue(midi))
		{
			out.log.push_back("notes.mid has no VENUE track, so it gets one with an opening light, look and camera cut");
		}

		if (out.lead_in)
		{
			pad_midi_start(midi, out.lead_in);

			if (note_lead_in == out.lead_in)
			{
				char seconds[32];
				std::snprintf(seconds, sizeof(seconds), "%.3f", first_note);
				out.log.push_back("the first note is " + std::string(seconds) + " s in, so " + std::to_string(out.lead_in) + " s of silence go before the song");
			}
		}

		out.data = write_midi(midi);
		return out;
	}

	inline prepared_midi prepare_notes_mid(const std::vector<std::uint8_t>& bytes, const midi_summary& summary, int drum_layout, double audio_seconds, std::uint32_t min_lead_in = 0)
	{
		prepare_options options;
		options.drum_layout = drum_layout;
		options.audio_seconds = audio_seconds;
		options.min_lead_in = min_lead_in;
		return prepare_notes_mid(bytes, summary, options);
	}

	// ---- Clone Hero / Moonscraper .chart to a Rock Band MIDI ----

	// song.ini's natural-HOPO settings, as YARG reads them (see hopo_threshold)
	struct hopo_settings
	{
		std::int64_t frequency = 0; // hopo_frequency, in the chart's ticks; 0 when unset
		int eighth_note = -1;       // eighthnote_hopo: 1 true, 0 false, -1 unset
		int freq_index = -1;        // hopofreq (0-5), -1 unset
	};

	// The natural HOPO threshold in ticks at `resolution` per beat, the way YARG works it out (YARG.Core,
	// MIT, read for behaviour: SongEntry.IniBase.cs and ChartReader.cs): hopo_frequency when it is above
	// 0; else a half beat with eighthnote_hopo true, a third with it false; else hopofreq's 1/24, 1/16,
	// 1/12, 1/8, 1/6 or 1/4 of a whole note for 0-5; else a third of a beat. A .chart adds
	// resolution / 192 to all but hopo_frequency, which makes the default Clone Hero's 65 at 192. A note
	// is a natural HOPO when it is at most this far after the previous one (MoonNote.cs).
	inline std::int64_t hopo_threshold(const hopo_settings& ini, std::int64_t resolution, bool chart)
	{
		if (ini.frequency > 0)
		{
			return ini.frequency;
		}

		static constexpr std::int64_t freq_denominators[] = {24, 16, 12, 8, 6, 4};
		std::int64_t ticks = resolution / 3;

		if (ini.eighth_note >= 0)
		{
			ticks = resolution / (ini.eighth_note ? 2 : 3);
		}
		else if (ini.freq_index >= 0 && ini.freq_index <= 5)
		{
			ticks = 4 * resolution / freq_denominators[ini.freq_index];
		}

		return chart ? ticks + static_cast<std::int64_t>(static_cast<double>(resolution) / 192.0) : ticks;
	}

	struct chart_options
	{
		hopo_settings hopo;            // song.ini's natural-HOPO settings
		int drum_mix = 0;              // the [mix N drumsN] layout written for every difficulty
		bool pro_drums = false;        // song.ini pro_drums: yellow, blue, green without a cymbal flag are toms
		int five_lane_drums = -1;      // song.ini five_lane_drums: 1 or 0, or -1 when not set (the drum sections decide)
		double audio_seconds = 0;      // length of the song's audio, when known: [end] waits for it
	};

	struct chart_result
	{
		midi_file midi;
		std::string error;              // set when nothing usable came out
		std::vector<std::string> notes; // what was changed or left out, for the log
		double end_seconds = 0;         // time of the [end] event, so the audio can be made at least that long
	};

	namespace detail
	{
		struct chart_line
		{
			std::uint64_t tick = 0;
			std::string kind;              // N, S, E, B, TS, A ...
			std::vector<std::int64_t> values;
			std::string text;              // an E event's text, without quotes
		};

		struct chart_section
		{
			std::string name;
			std::vector<chart_line> lines;
		};

		inline std::string_view trim(std::string_view s)
		{
			while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
			{
				s.remove_prefix(1);
			}

			while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
			{
				s.remove_suffix(1);
			}

			return s;
		}

		inline bool parse_int(std::string_view s, std::int64_t& out)
		{
			s = trim(s);
			bool negative = false;

			if (!s.empty() && (s.front() == '-' || s.front() == '+'))
			{
				negative = s.front() == '-';
				s.remove_prefix(1);
			}

			if (s.empty())
			{
				return false;
			}

			std::int64_t v = 0;

			for (const char c : s)
			{
				if (c < '0' || c > '9' || v > (INT64_MAX - 9) / 10)
				{
					return false;
				}

				v = v * 10 + (c - '0');
			}

			out = negative ? -v : v;
			return true;
		}

		// Splits the file into [Section] { ... } blocks; [Song] lines keep "key = value" in text
		inline std::vector<chart_section> parse_chart(std::string_view text)
		{
			std::vector<chart_section> sections;
			chart_section* current = nullptr;
			bool inside = false;

			if (text.substr(0, 3) == "\xEF\xBB\xBF")
			{
				text.remove_prefix(3);
			}

			while (!text.empty())
			{
				const std::size_t eol = text.find('\n');
				const std::string_view line = trim(text.substr(0, eol));
				text = eol == std::string_view::npos ? std::string_view{} : text.substr(eol + 1);

				if (line.empty())
				{
					continue;
				}

				if (!inside && line.front() == '[' && line.back() == ']')
				{
					current = &sections.emplace_back();
					current->name = std::string(line.substr(1, line.size() - 2));
					continue;
				}

				if (line == "{")
				{
					inside = current != nullptr;
					continue;
				}

				if (line == "}")
				{
					inside = false;
					current = nullptr;
					continue;
				}

				if (!inside || !current)
				{
					continue;
				}

				const std::size_t eq = line.find('=');

				if (eq == std::string_view::npos)
				{
					continue;
				}

				chart_line out;
				const std::string_view key = trim(line.substr(0, eq));
				std::string_view rest = trim(line.substr(eq + 1));
				std::int64_t tick = 0;

				if (current->name == "Song" || !parse_int(key, tick) || tick < 0)
				{
					// [Song]: keep "key=value"; other lines without a tick are skipped
					if (current->name == "Song")
					{
						out.kind = std::string(key);
						out.text = std::string(rest.size() >= 2 && rest.front() == '"' && rest.back() == '"' ? rest.substr(1, rest.size() - 2) : rest);
						current->lines.push_back(std::move(out));
					}

					continue;
				}

				out.tick = static_cast<std::uint64_t>(tick);
				const std::size_t space = rest.find(' ');
				out.kind = std::string(rest.substr(0, space));
				rest = space == std::string_view::npos ? std::string_view{} : trim(rest.substr(space + 1));

				if (out.kind == "E")
				{
					if (rest.size() >= 2 && rest.front() == '"')
					{
						const std::size_t close = rest.find('"', 1);
						rest = rest.substr(1, close == std::string_view::npos ? std::string_view::npos : close - 1);
					}

					out.text = std::string(rest);
				}
				else
				{
					while (!rest.empty())
					{
						const std::size_t next = rest.find(' ');
						std::int64_t v = 0;

						if (parse_int(rest.substr(0, next), v))
						{
							out.values.push_back(v);
						}

						rest = next == std::string_view::npos ? std::string_view{} : trim(rest.substr(next + 1));
					}
				}

				current->lines.push_back(std::move(out));
			}

			return sections;
		}

		// Builds one MIDI track from events in any order: at one tick, the name first, then text, then
		// note-offs, then note-ons
		struct track_builder
		{
			struct item
			{
				std::uint32_t tick;
				int order;
				midi_event event;
			};

			std::vector<item> items;

			void text(std::uint32_t tick, std::string_view s, std::uint8_t type = 0x01)
			{
				midi_event e;
				e.tick = tick;
				e.status = 0xFF;
				e.meta_type = type;
				e.data.assign(s.begin(), s.end());
				items.push_back({tick, type == 0x03 ? 0 : 1, std::move(e)});
			}

			void note(std::uint32_t tick, std::uint32_t length, std::uint8_t pitch)
			{
				midi_event on;
				on.tick = tick;
				on.status = 0x90;
				on.data = {pitch, 96};
				items.push_back({tick, 3, std::move(on)});

				midi_event off;
				off.tick = tick + std::max<std::uint32_t>(length, 1);
				off.status = 0x80;
				off.data = {pitch, 0};
				items.push_back({off.tick, 2, std::move(off)});
			}

			midi_track build()
			{
				std::stable_sort(items.begin(), items.end(), [](const item& a, const item& b) { return a.tick != b.tick ? a.tick < b.tick : a.order < b.order; });
				midi_track track;

				for (item& i : items)
				{
					track.events.push_back(std::move(i.event));
				}

				return track;
			}
		};

		// Note lengths: the customs' common short length, cut where the same pitch starts again
		constexpr std::uint32_t short_note = 60;

		struct out_note
		{
			std::uint32_t tick;
			std::uint32_t length; // 0: a short note
			std::uint8_t pitch;
		};

		// Adds notes, cutting each one short of the next note of the same pitch
		inline void add_notes(track_builder& track, std::vector<out_note> notes)
		{
			std::stable_sort(notes.begin(), notes.end(), [](const out_note& a, const out_note& b) { return a.pitch != b.pitch ? a.pitch < b.pitch : a.tick < b.tick; });

			for (std::size_t i = 0; i < notes.size(); i++)
			{
				if (i + 1 < notes.size() && notes[i + 1].pitch == notes[i].pitch && notes[i + 1].tick == notes[i].tick)
				{
					continue; // duplicate
				}

				std::uint32_t length = notes[i].length ? notes[i].length : short_note;

				if (i + 1 < notes.size() && notes[i + 1].pitch == notes[i].pitch)
				{
					length = std::min(length, notes[i + 1].tick - notes[i].tick);
				}

				track.note(notes[i].tick, std::max<std::uint32_t>(length, 1), notes[i].pitch);
			}
		}

		// A section name as Onyx writes one Rock Band does not know: tags and anything but printable
		// ASCII removed, words joined by '_', square brackets made round (the only ASCII it found that
		// breaks), and an x_ in front of a leading digit (which it found crashes practice mode).
		// Written as "[section name]", the form of the RB1 and RB2 songs.
		inline std::string section_name(std::string_view name)
		{
			std::string words;
			bool in_tag = false;

			for (const char c : name)
			{
				if (c == '<')
				{
					in_tag = true;
				}
				else if (c == '>' && in_tag)
				{
					in_tag = false;
				}
				else if (!in_tag && c >= 0x20 && c <= 0x7E)
				{
					words += c == '_' ? ' ' : c == '[' ? '(' : c == ']' ? ')' : c;
				}
			}

			std::string out;

			for (std::size_t i = 0; i < words.size();)
			{
				const std::size_t start = words.find_first_not_of(' ', i);

				if (start == std::string::npos)
				{
					break;
				}

				const std::size_t stop = std::min(words.find(' ', start), words.size());
				out += (out.empty() ? "" : "_") + words.substr(start, stop - start);
				i = stop;
			}

			if (!out.empty() && out[0] >= '0' && out[0] <= '9')
			{
				out = "x_" + out;
			}

			return out;
		}

		// One guitar instant: its frets (-1 for a lone open note), whether it is a HOPO, how long it is
		// held (0: not a sustain), and where the next instant starts
		struct guitar_instant
		{
			std::uint32_t at = 0;
			std::uint32_t next = 0;
			std::vector<int> frets;
			bool hopo = false;
			std::uint32_t length = 0;
		};

		// ---- Reduced difficulties ----
		//
		// A difficulty a chart lacks is made from the nearest harder one by rules measured on the official
		// Rock Band charts in the library (RB1, RB2, LEGO and RB4 exports, 512 guitar/bass tracks and 256 drum
		// tracks with all four difficulties): each rule was chosen by how well its output matches the
		// official lower difficulty made from the official Expert. Not Harmonix's method, which is by hand.

		// How strong a tick's place in the bar is, at 480 ticks per beat: 0 every two beats, 1 on the beat,
		// 2 on an eighth, 3 on a triplet eighth, 4 on a sixteenth, 5 anywhere else
		inline int metric_strength(std::uint32_t at)
		{
			constexpr std::uint32_t grids[]{960, 480, 240, 160, 120};

			for (int i = 0; i < 5; i++)
			{
				if (at % grids[i] == 0)
				{
					return i;
				}
			}

			return 5;
		}

		// Which of the sorted ticks a reduced difficulty keeps. cell > 0: in each cell of that many ticks,
		// the tick on the strongest place, the earliest on a tie. cell == 0: every tick at least min_gap after
		// the last one kept.
		inline std::vector<std::size_t> reduce_keep(const std::vector<std::uint32_t>& ats, std::uint32_t cell, std::uint32_t min_gap)
		{
			std::vector<std::size_t> keep;

			for (std::size_t i = 0; i < ats.size(); i++)
			{
				if (cell)
				{
					if (!keep.empty() && ats[keep.back()] / cell == ats[i] / cell)
					{
						if (metric_strength(ats[i]) < metric_strength(ats[keep.back()]))
						{
							keep.back() = i;
						}

						continue;
					}

					keep.push_back(i);
				}
				else if (keep.empty() || ats[i] - ats[keep.back()] >= min_gap)
				{
					keep.push_back(i);
				}
			}

			return keep;
		}

		// Guitar, bass or keys from a harder difficulty to `target` (1 Hard, 2 Medium, 3 Easy). Measured
		// against the official charts (median per track; precision is the share of these notes the official
		// difficulty also has, at the same tick):
		// - Hard: notes at least 1/3 beat apart, all five lanes. Precision 0.90, recall 0.99, 1.05x the
		//   official count, the same frets at 93% of shared ticks.
		// - Medium: the strongest place in each beat, five lanes folded to four. Precision 0.84, recall
		//   0.82, 1.02x; same frets 64%.
		// - Easy: the strongest place in each two beats, single notes on three lanes. Precision 0.80, recall
		//   0.67, 0.95x; same frets 64%.
		// Chords keep their lowest and highest fret (Easy the lowest alone); lanes fold as fret * (lanes - 1)
		// / 4, rounded. Medium and Easy are all strums; a Hard note stays a HOPO only when the note before it
		// was kept. Sustains keep their length, which already ends short of the original next note.
		inline std::vector<guitar_instant> reduce_five_fret(const std::vector<guitar_instant>& in, int target)
		{
			std::vector<std::uint32_t> ats;

			for (const guitar_instant& g : in)
			{
				ats.push_back(g.at);
			}

			const std::vector<std::size_t> keep = reduce_keep(ats, target == 1 ? 0 : target == 2 ? 480 : 960, 160);
			const int lanes = target == 1 ? 5 : target == 2 ? 4 : 3;
			std::vector<guitar_instant> out;

			for (std::size_t k = 0; k < keep.size(); k++)
			{
				guitar_instant g = in[keep[k]];
				std::vector<int> frets = g.frets;

				for (int& f : frets)
				{
					f = std::clamp(f, 0, 4);
				}

				std::sort(frets.begin(), frets.end());

				if (frets.size() > 1)
				{
					frets = target == 3 ? std::vector<int>{frets.front()} : std::vector<int>{frets.front(), frets.back()};
				}

				g.frets.clear();

				for (const int f : frets)
				{
					const int lane = lanes == 5 ? f : std::min(lanes - 1, (f * (lanes - 1) + 2) / 4);

					if (std::find(g.frets.begin(), g.frets.end(), lane) == g.frets.end())
					{
						g.frets.push_back(lane);
					}
				}

				g.hopo = target == 1 && g.hopo && g.frets.size() == 1 && k > 0 && keep[k - 1] + 1 == keep[k];
				g.next = k + 1 < keep.size() ? in[keep[k + 1]].at : g.at + short_note;
				out.push_back(std::move(g));
			}

			return out;
		}

		// Drums from a harder difficulty to `target` (1 Hard, 2 Medium, 3 Easy): one instant per half beat
		// (Hard) or per beat (Medium, Easy), at the strongest place in it; a kick only when the last kept
		// kick is half a beat (Hard), a beat (Medium) or two beats (Easy) back; at most two gems at once, two
		// pads before a kick (the lowest lanes first); no double kicks. Measured against the official charts
		// on every gem (median per track): Hard F1 0.90 at 1.08x the official count, Medium 0.79 at 0.90x,
		// Easy 0.70 at 1.26x.
		struct drum_instant
		{
			std::uint32_t at = 0;
			bool lane[5]{};
			int kind[3]{};
			bool double_kick = false;
		};

		inline std::vector<drum_instant> reduce_drums(const std::vector<drum_instant>& in, int target)
		{
			std::vector<std::uint32_t> ats;

			for (const drum_instant& h : in)
			{
				ats.push_back(h.at);
			}

			const std::uint32_t kick_gap = target == 1 ? 240 : target == 2 ? 480 : 960;
			std::vector<drum_instant> out;
			std::uint32_t last_kick = 0;
			bool kicked = false;

			for (const std::size_t i : reduce_keep(ats, target == 1 ? 240 : 480, 0))
			{
				drum_instant h = in[i];
				h.double_kick = false;

				if (h.lane[0])
				{
					if (kicked && h.at - last_kick < kick_gap)
					{
						h.lane[0] = false;
					}
					else
					{
						kicked = true;
						last_kick = h.at;
					}
				}

				int pads = 0;

				for (int l = 1; l < 5; l++)
				{
					if (h.lane[l] && ++pads > 2)
					{
						// red is always among the first two, so l >= 2 here
						h.lane[l] = false;
						h.kind[l - 2] = 0;
					}
				}

				if (h.lane[0] && pads >= 2)
				{
					h.lane[0] = false;
				}

				if (h.lane[0] || pads)
				{
					out.push_back(h);
				}
			}

			return out;
		}

		// Rock Band has no open notes. Onyx's way (Guitar.hs, noOpenNotesNewAlgorithm) keeps the shape of
		// the passage: open notes and the single notes that climb away from them move up a lane (the open
		// note to green), while chords, orange notes and the single notes that step down to them stay.
		// Returns how many open notes there were and how many other instants moved.
		inline std::pair<std::size_t, std::size_t> shift_open_notes(std::vector<guitar_instant>& instants)
		{
			const std::size_t n = instants.size();
			const auto single = [&](std::size_t i) { return instants[i].frets.size() == 1; };
			const auto fret = [&](std::size_t i) { return instants[i].frets[0]; };
			const auto is = [&](std::size_t i, int f) { return i < n && single(i) && fret(i) == f; };

			std::size_t opens = 0;

			for (std::size_t i = 0; i < n; i++)
			{
				opens += is(i, -1) ? 1 : 0;
			}

			if (!opens)
			{
				return {0, 0};
			}

			// "open G R Y B O" would wrap; it becomes "open G Y R B O" first (then "G R Y R B O"), both
			// ways round
			const auto fix_wrapping = [&](bool backwards)
			{
				const auto at = [&](std::size_t k) { return backwards ? n - 1 - k : k; };
				const auto run = [&](std::size_t& k, int f)
				{
					const std::size_t from = k;

					while (k < n && is(at(k), f))
					{
						k++;
					}

					return std::pair<std::size_t, std::size_t>{from, k};
				};

				for (std::size_t k = 0; k < n;)
				{
					std::size_t j = k;
					const auto o = run(j, -1);
					const auto g = run(j, 0);
					const auto r = run(j, 1);
					const auto y = run(j, 2);
					const auto b = run(j, 3);

					if (o.first == o.second || g.first == g.second || r.first == r.second || y.first == y.second || b.first == b.second || !is(at(j), 4))
					{
						k++;
						continue;
					}

					for (std::size_t m = r.first; m < r.second; m++)
					{
						instants[at(m)].frets[0] = 2;
					}

					for (std::size_t m = y.first; m < y.second; m++)
					{
						instants[at(m)].frets[0] = 1;
					}

					k = j;
				}
			};

			fix_wrapping(false);
			fix_wrapping(true);

			enum class mark { none, low, high };
			std::vector<mark> marks(n, mark::none);

			for (std::size_t i = 0; i < n; i++)
			{
				marks[i] = !single(i) ? mark::high : fret(i) == -1 ? mark::low : fret(i) == 4 ? mark::high : mark::none;
			}

			// A marked single note spreads its mark to the unmarked single notes next to it that keep
			// stepping the right way: high to the same fret or one down, low to the same fret or one up
			const auto spread = [&](mark m, int step_a, int step_b)
			{
				const auto pass = [&](bool backwards)
				{
					for (std::size_t k = 0; k + 1 < n; k++)
					{
						const std::size_t i = backwards ? n - 1 - k : k;
						const std::size_t j = backwards ? i - 1 : i + 1;

						if (marks[i] == m && single(i) && marks[j] == mark::none && single(j))
						{
							const int step = fret(j) - fret(i);

							if (step == step_a || step == step_b)
							{
								marks[j] = m;
							}
						}
					}
				};

				pass(false);
				pass(true);
			};

			spread(mark::high, 0, -1);
			spread(mark::low, 0, 1);

			for (std::size_t i = 0; i < n; i++)
			{
				if (is(i, -1))
				{
					marks[i] = mark::none;
				}
			}

			// An unmarked run with a low (or the start of the song, for the first run) before it and a low
			// (or the end) after it goes low too; whatever is left stays where it is
			for (std::size_t i = 0; i < n;)
			{
				if (marks[i] != mark::none)
				{
					i++;
					continue;
				}

				std::size_t j = i;

				while (j < n && marks[j] == mark::none)
				{
					j++;
				}

				if ((i == 0 || marks[i - 1] == mark::low) && (j == n || marks[j] == mark::low))
				{
					std::fill(marks.begin() + static_cast<std::ptrdiff_t>(i), marks.begin() + static_cast<std::ptrdiff_t>(j), mark::low);
				}

				i = j;
			}

			std::size_t shifted = 0;

			for (std::size_t i = 0; i < n; i++)
			{
				const int delta = marks[i] == mark::low ? 1 : 0;
				shifted += delta && fret(i) != -1 ? 1 : 0;

				for (int& f : instants[i].frets)
				{
					f = std::clamp(f + delta, 0, 4);
				}
			}

			return {opens, shifted};
		}
	}

	// Clone Hero's guitar marks, which Rock Band has not got, read as YARG reads a notes.mid (YARG.Core
	// MidReader.cs and MidReader.ProcessLists.cs, MIT, read for behaviour) and written as Rock Band notes:
	// - Open notes: with an ENHANCED_OPENS text event in the part, the note below each difficulty's green
	//   (95, 83, 71, 59); and every note inside a Phase Shift open sysex phrase. Each becomes green, the
	//   chart converter's plain rule; an open beside other frets is dropped.
	// - Taps: note 104 (every difficulty) and Phase Shift tap sysex phrases. Rock Band has no taps, so each
	//   becomes a forced HOPO.
	// Every note's kind is decided as YARG decides it and then held by a force marker of its own (base + 5
	// HOPO, base + 6 strum), so Rock Band's rule never decides: a single note no further than the HOPO
	// threshold after the previous note is a natural HOPO unless that note has its fret (an open is a fret
	// of its own); sysex phrases apply first, a tap overrides all forcing, and a forced HOPO marker wins
	// over a forced strum one. Phrases and markers cover their start tick up to, not including, their end.
	// Keys get the open notes and no markers (Rock Band's keys have no HOPOs). The marks themselves go:
	// note 104, the open and tap sysex events, ENHANCED_OPENS. Returns one log line per part read.
	inline std::vector<std::string> read_clone_hero_guitar(midi_file& midi, std::uint32_t hopo_threshold)
	{
		static constexpr std::uint8_t bases[4]{96, 84, 72, 60}; // Expert first
		std::vector<std::string> log;
		using spans = std::vector<std::pair<std::uint32_t, std::uint32_t>>;

		const auto covered = [](const spans& list, std::uint32_t at)
		{
			return std::any_of(list.begin(), list.end(), [&](const auto& s) { return s.first <= at && at < std::max(s.second, s.first + 1); });
		};

		const auto text_of = [](const midi_event& e)
		{
			return std::string_view(reinterpret_cast<const char*>(e.data.data()), e.data.size());
		};

		const auto is_text = [](const midi_event& e)
		{
			return e.status == 0xFF && e.meta_type >= 0x01 && e.meta_type <= 0x07 && e.meta_type != 0x03;
		};

		const auto ps_mark = [](const midi_event& e)
		{
			const auto ps = e.status == 0xF0 ? detail::read_ps_sysex(e.data.data(), e.data.size()) : std::nullopt;
			return ps && (ps->code == 1 || ps->code == 4) ? ps : std::nullopt;
		};

		for (midi_track& track : midi.tracks)
		{
			const std::string_view name = track.name();

			if (!detail::is_five_fret_part(name))
			{
				continue;
			}

			const bool keys = name == "PART KEYS";
			bool enhanced = false;
			bool marked = false;

			for (const midi_event& e : track.events)
			{
				enhanced |= is_text(e) && detail::is_enhanced_opens(text_of(e));
				marked |= ps_mark(e).has_value() || ((e.status & 0xF0) == 0x90 && e.data.size() == 2 && e.data[0] == 104 && e.data[1]);
			}

			if (!enhanced && !marked)
			{
				continue;
			}

			struct hit
			{
				std::uint8_t mask = 0; // frets in bits 0 to 4, an open note in bit 5
				std::uint32_t length[6]{};
			};

			std::map<std::uint32_t, hit> hits[4];
			spans taps;          // note 104
			spans phrases[4][2]; // per difficulty: Phase Shift opens, taps
			spans forced[4][2];  // per difficulty: HOPO, strum markers
			std::map<std::uint8_t, std::vector<std::uint32_t>> open;
			std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint32_t> open_phrases;

			const auto take = [&](std::uint8_t pitch, std::uint32_t at, std::uint32_t end)
			{
				if (pitch == 104)
				{
					taps.emplace_back(at, end);
					return;
				}

				for (int d = 0; d < 4; d++)
				{
					const int lane = pitch - bases[d];

					if ((lane >= 0 && lane <= 4) || (enhanced && lane == -1))
					{
						const int bit = lane < 0 ? 5 : lane;
						hit& h = hits[d][at];
						h.mask |= static_cast<std::uint8_t>(1 << bit);
						h.length[bit] = std::max(h.length[bit], end - at);
					}
					else if (lane == 5 || lane == 6)
					{
						forced[d][lane - 5].emplace_back(at, end);
					}
				}
			};

			for (const midi_event& e : track.events)
			{
				if (const auto ps = ps_mark(e))
				{
					const auto key = std::make_pair(ps->difficulty, ps->code);

					if (ps->start)
					{
						open_phrases.try_emplace(key, e.tick);
					}
					else if (const auto it = open_phrases.find(key); it != open_phrases.end())
					{
						for (int d = 0; d < 4; d++)
						{
							if (ps->difficulty == 0xFF || ps->difficulty == 3 - d)
							{
								phrases[d][ps->code == 1 ? 0 : 1].emplace_back(it->second, e.tick);
							}
						}

						open_phrases.erase(it);
					}

					continue;
				}

				const int hi = e.status & 0xF0;

				if ((hi != 0x80 && hi != 0x90) || e.data.size() != 2)
				{
					continue;
				}

				if (hi == 0x90 && e.data[1])
				{
					open[e.data[0]].push_back(e.tick);
				}
				else if (auto& q = open[e.data[0]]; !q.empty())
				{
					take(e.data[0], q.front(), e.tick);
					q.erase(q.begin());
				}
			}

			for (const auto& [pitch, q] : open)
			{
				for (const std::uint32_t at : q)
				{
					take(pitch, at, at);
				}
			}

			detail::made_notes made;
			std::set<std::uint8_t> cleared{104};
			std::size_t tapped = 0, opens = 0, dropped = 0;

			for (int d = 0; d < 4; d++)
			{
				for (int p = bases[d] - (enhanced ? 1 : 0); p <= bases[d] + 6; p++)
				{
					cleared.insert(static_cast<std::uint8_t>(p));
				}

				// Phase Shift open phrases first: every note in one is an open note
				for (auto& [at, h] : hits[d])
				{
					if (covered(phrases[d][0], at) && (h.mask & 0x1F))
					{
						h.length[5] = *std::max_element(std::begin(h.length), std::end(h.length));
						h.mask = 0x20;
					}
				}

				std::uint8_t previous = 0;
				std::uint32_t previous_at = 0;

				for (auto it = hits[d].begin(); it != hits[d].end(); ++it)
				{
					const auto& [at, h] = *it;
					const bool single = (h.mask & (h.mask - 1)) == 0;
					bool hopo = it != hits[d].begin() && single && (previous & h.mask) == 0 && at - previous_at <= hopo_threshold;
					const bool tap = covered(phrases[d][1], at) || covered(taps, at);

					if (tap || covered(forced[d][0], at))
					{
						hopo = true;
					}
					else if (covered(forced[d][1], at))
					{
						hopo = false;
					}

					tapped += tap;
					previous = h.mask;
					previous_at = at;

					for (int f = 0; f < 5; f++)
					{
						if (h.mask >> f & 1)
						{
							made[static_cast<std::uint8_t>(bases[d] + f)][at] = std::max<std::uint32_t>(1, h.length[f]);
						}
					}

					if (h.mask & 0x20)
					{
						if (h.mask & 0x1F)
						{
							dropped++;
						}
						else
						{
							opens++;
							made[bases[d]][at] = std::max<std::uint32_t>(1, h.length[5]);
						}
					}

					if (!keys)
					{
						const auto next = std::next(it);
						made[static_cast<std::uint8_t>(bases[d] + (hopo ? 5 : 6))][at] = std::clamp<std::uint32_t>(next == hits[d].end() ? 60 : next->first - at, 1, 60);
					}
				}
			}

			detail::replace_part_notes(track, [&](const midi_event& e)
			{
				return (detail::is_note_event(e) && cleared.contains(e.data[0])) || ps_mark(e).has_value() || (is_text(e) && detail::is_enhanced_opens(text_of(e)));
			}, made);

			log.push_back(std::string(name) + ": Clone Hero's marks read as YARG reads them: " + std::to_string(tapped) + " tap note(s) made forced HOPOs, " +
				std::to_string(opens) + " open note(s) made green, " + std::to_string(dropped) + " open note(s) beside other frets dropped" +
				(keys ? "" : "; every note holds its HOPO or strum with a marker"));
		}

		return log;
	}

	// A part whose notes.mid lacks a difficulty (Clone Hero charts are often Expert only; one library song
	// is) gets it as the chart converter makes one: from the nearest difficulty it has, harder first at
	// equal distance, reduced by the measured rules (see "Reduced difficulties") when that one is harder
	// and copied when it is easier. Guitar and bass HOPOs on the source are read as Rock Band reads them:
	// a force marker (base + 5 HOPO, base + 6 strum) over the note, else one note within the song's
	// hopo_threshold of the previous that shares no fret with it (so not one after a chord that holds its
	// fret: YARG's ChordHopoCancellation, which it sets for every .mid). Each guitar or bass note made gets a force
	// marker of its own, as on the chart path, so the game's rule never decides for it; keys have none.
	// Drum gems keep their place, so the file's tom markers still say tom or cymbal for them. Leftover
	// markers on an empty difficulty go. Returns one log line per part filled.
	inline std::vector<std::string> fill_missing_difficulties(midi_file& midi, std::uint32_t hopo_threshold)
	{
		static constexpr std::uint8_t bases[4]{96, 84, 72, 60}; // Expert first, as the reductions count
		static constexpr std::string_view names[4]{"Expert", "Hard", "Medium", "Easy"};
		std::vector<std::string> log;

		for (midi_track& track : midi.tracks)
		{
			const std::string_view name = track.name();
			const bool drums = name == "PART DRUMS";
			const bool keys = name == "PART KEYS";

			if (!drums && !keys && name != "PART GUITAR" && name != "PART BASS")
			{
				continue;
			}

			struct hit
			{
				bool lane[5]{};
				std::uint32_t length[5]{};
			};

			std::map<std::uint32_t, hit> hits[4];
			std::vector<std::pair<std::uint32_t, std::uint32_t>> forced[4][2]; // per difficulty: HOPO, strum spans
			std::map<std::uint8_t, std::vector<std::uint32_t>> open;

			const auto take = [&](std::uint8_t pitch, std::uint32_t at, std::uint32_t end)
			{
				for (int d = 0; d < 4; d++)
				{
					if (pitch >= bases[d] && pitch <= bases[d] + 4)
					{
						hit& h = hits[d][at];
						h.lane[pitch - bases[d]] = true;
						h.length[pitch - bases[d]] = std::max(h.length[pitch - bases[d]], end - at);
					}
					else if (!drums && (pitch == bases[d] + 5 || pitch == bases[d] + 6))
					{
						forced[d][pitch - bases[d] - 5].emplace_back(at, end);
					}
				}
			};

			for (const midi_event& e : track.events)
			{
				const int hi = e.status & 0xF0;

				if ((hi != 0x80 && hi != 0x90) || e.data.size() != 2)
				{
					continue;
				}

				if (hi == 0x90 && e.data[1])
				{
					open[e.data[0]].push_back(e.tick);
				}
				else if (auto& q = open[e.data[0]]; !q.empty())
				{
					take(e.data[0], q.front(), e.tick);
					q.erase(q.begin());
				}
			}

			for (const auto& [pitch, q] : open)
			{
				for (const std::uint32_t at : q)
				{
					take(pitch, at, at);
				}
			}

			bool has[4]{};
			int count = 0;

			for (int d = 0; d < 4; d++)
			{
				has[d] = !hits[d].empty();
				count += has[d];
			}

			if (count == 0 || count == 4)
			{
				continue;
			}

			detail::made_notes made;
			std::vector<std::string> filled;
			std::set<std::uint8_t> cleared;

			const auto covered = [](const std::vector<std::pair<std::uint32_t, std::uint32_t>>& spans, std::uint32_t at)
			{
				return std::any_of(spans.begin(), spans.end(), [&](const auto& s) { return s.first <= at && at < std::max(s.second, s.first + 1); });
			};

			for (int d = 0; d < 4; d++)
			{
				if (has[d])
				{
					continue;
				}

				int from = -1;

				for (int step = 1; step < 4 && from < 0; step++)
				{
					for (const int candidate : {d - step, d + step})
					{
						if (from < 0 && candidate >= 0 && candidate < 4 && has[candidate])
						{
							from = candidate;
						}
					}
				}

				filled.push_back(std::string(names[d]) + (from < d ? " reduced from " : " copied from ") + std::string(names[from]));

				for (int p = bases[d]; p <= bases[d] + (drums ? 4 : 6); p++)
				{
					cleared.insert(static_cast<std::uint8_t>(p));
				}

				if (drums)
				{
					std::vector<detail::drum_instant> instants;

					for (const auto& [at, h] : hits[from])
					{
						detail::drum_instant x;
						x.at = at;

						for (int l = 0; l < 5; l++)
						{
							x.lane[l] = h.lane[l];
						}

						instants.push_back(x);
					}

					if (from < d)
					{
						instants = detail::reduce_drums(instants, d);
					}

					for (const detail::drum_instant& x : instants)
					{
						for (int l = 0; l < 5; l++)
						{
							if (x.lane[l])
							{
								made[static_cast<std::uint8_t>(bases[d] + l)][x.at] = std::max<std::uint32_t>(1, hits[from][x.at].length[l]);
							}
						}
					}

					continue;
				}

				std::vector<detail::guitar_instant> instants;
				std::uint8_t previous = 0;
				std::uint32_t previous_at = 0;

				for (auto it = hits[from].begin(); it != hits[from].end(); ++it)
				{
					const auto& [at, h] = *it;
					detail::guitar_instant g;
					std::uint8_t colours = 0;

					for (int f = 0; f < 5; f++)
					{
						if (h.lane[f])
						{
							colours |= static_cast<std::uint8_t>(1 << f);
							g.frets.push_back(f);
							g.length = std::max(g.length, h.length[f]);
						}
					}

					g.hopo = it != hits[from].begin() && g.frets.size() == 1 && at - previous_at <= hopo_threshold && (previous & colours) == 0;

					if (covered(forced[from][0], at))
					{
						g.hopo = true;
					}
					else if (covered(forced[from][1], at))
					{
						g.hopo = false;
					}

					g.at = at;
					g.next = std::next(it) != hits[from].end() ? std::next(it)->first : at + 60;
					previous = colours;
					previous_at = at;
					instants.push_back(std::move(g));
				}

				if (from < d)
				{
					instants = detail::reduce_five_fret(instants, d);
				}

				for (const detail::guitar_instant& g : instants)
				{
					for (const int f : g.frets)
					{
						made[static_cast<std::uint8_t>(bases[d] + f)][g.at] = std::max<std::uint32_t>(1, g.length);
					}

					if (!keys)
					{
						made[static_cast<std::uint8_t>(bases[d] + (g.hopo ? 5 : 6))][g.at] = std::clamp<std::uint32_t>(g.next - g.at, 1, 60);
					}
				}
			}

			// Out with what was on the empty difficulties (markers with no notes), in with the notes made
			detail::replace_part_notes(track, [&](const midi_event& e) { return detail::is_note_event(e) && cleared.contains(e.data[0]); }, made);
			std::string list;

			for (const std::string& f : filled)
			{
				list += (list.empty() ? "" : ", ") + f;
			}

			log.push_back(std::string(name) + " had no notes on some difficulties: " + list);
		}

		return log;
	}

	// Converts a .chart to a Rock Band MIDI at 480 ticks per beat: TEMPO TRACK, PART GUITAR, PART BASS and
	// PART KEYS (from the *Single, *DoubleBass and *Keyboard tracks), PART DRUMS, EVENTS, BEAT and a
	// minimal VENUE. What Rock Band has no place for is
	// mapped or dropped and listed in notes: taps become forced HOPOs, open notes become green with the
	// passage around them moved up a lane (an open note under a chord is dropped), lyrics become an
	// unpitched vocals part (they carry no pitch). Where Onyx (the usual converter) has a rule for the same problem,
	// this follows it; the comments say where.
	inline chart_result chart_to_midi(std::string_view text, const chart_options& options)
	{
		using detail::chart_line;
		chart_result result;
		const std::vector<detail::chart_section> sections = detail::parse_chart(text);

		const auto find = [&](std::string_view name) -> const detail::chart_section*
		{
			for (const auto& s : sections)
			{
				if (s.name == name)
				{
					return &s;
				}
			}

			return nullptr;
		};

		std::int64_t resolution = 192;

		if (const auto* song = find("Song"))
		{
			for (const chart_line& l : song->lines)
			{
				std::int64_t v = 0;

				if (l.kind == "Resolution" && detail::parse_int(l.text, v) && v > 0 && v <= 100000)
				{
					resolution = v;
				}
				else if (l.kind == "Offset" && detail::trim(l.text) != "0" && detail::trim(l.text) != "0.0")
				{
					result.notes.push_back("the chart's Offset (" + l.text + " s) is ignored, as YARG ignores it (song.ini's delay is applied)");
				}
			}
		}

		const std::uint64_t res = static_cast<std::uint64_t>(resolution);
		const std::uint64_t hopo_ticks = static_cast<std::uint64_t>(std::max<std::int64_t>(0, hopo_threshold(options.hopo, resolution, true)));
		const auto out = [&](std::uint64_t tick) { return static_cast<std::uint32_t>((tick * 480 * 2 + res) / (res * 2)); };

		// Tempo map and time signatures
		struct tempo
		{
			std::uint64_t tick;
			std::uint64_t milli_bpm;
		};

		struct signature
		{
			std::uint64_t tick;
			std::uint32_t numerator;
			std::uint32_t denominator_exp;
		};

		std::vector<tempo> tempos;
		std::vector<signature> signatures;

		if (const auto* sync = find("SyncTrack"))
		{
			for (const chart_line& l : sync->lines)
			{
				if (l.kind == "B" && !l.values.empty() && l.values[0] > 0)
				{
					tempos.push_back({l.tick, static_cast<std::uint64_t>(l.values[0])});
				}
				else if (l.kind == "TS" && !l.values.empty() && l.values[0] > 0 && l.values[0] < 256)
				{
					const std::int64_t exp = l.values.size() > 1 ? l.values[1] : 2;
					signatures.push_back({l.tick, static_cast<std::uint32_t>(l.values[0]), static_cast<std::uint32_t>(std::clamp<std::int64_t>(exp, 0, 6))});
				}
			}
		}

		const auto by_tick = [](const auto& a, const auto& b) { return a.tick < b.tick; };
		std::stable_sort(tempos.begin(), tempos.end(), by_tick);
		std::stable_sort(signatures.begin(), signatures.end(), by_tick);

		if (tempos.empty() || tempos.front().tick != 0)
		{
			tempos.insert(tempos.begin(), {0, 120000});
		}

		if (signatures.empty() || signatures.front().tick != 0)
		{
			signatures.insert(signatures.begin(), {0, 4, 2});
		}

		const auto seconds_at = [&](std::uint64_t tick)
		{
			double seconds = 0;

			for (std::size_t i = 0; i < tempos.size() && tempos[i].tick < tick; i++)
			{
				const std::uint64_t end = i + 1 < tempos.size() ? std::min(tempos[i + 1].tick, tick) : tick;
				seconds += static_cast<double>(end - tempos[i].tick) / static_cast<double>(res) * 60000.0 / static_cast<double>(tempos[i].milli_bpm);
			}

			return seconds;
		};

		// Measure starts (chart ticks) up to and past a tick
		const auto measures_until = [&](std::uint64_t until)
		{
			std::vector<std::pair<std::uint64_t, const signature*>> measures;

			for (std::size_t i = 0; i < signatures.size(); i++)
			{
				const signature& s = signatures[i];
				const std::uint64_t length = std::max<std::uint64_t>(1, s.numerator * res * 4 >> s.denominator_exp);
				const std::uint64_t stop = i + 1 < signatures.size() ? signatures[i + 1].tick : until + length;

				for (std::uint64_t t = s.tick; t < stop && t <= until + length; t += length)
				{
					measures.emplace_back(t, &s);
				}
			}

			return measures;
		};

		std::uint64_t first_note = UINT64_MAX;
		std::uint64_t last_end = 0;

		const auto saw_note = [&](std::uint64_t tick, std::uint64_t length)
		{
			first_note = std::min(first_note, tick);
			last_end = std::max(last_end, tick + length);
		};

		constexpr std::string_view difficulties[4]{"Expert", "Hard", "Medium", "Easy"};
		constexpr std::uint8_t bases[4]{96, 84, 72, 60};

		// A difficulty the chart lacks is reduced from the nearest harder one it has (see reduce_five_fret
		// and reduce_drums), or else copied from the nearest easier one: an empty difficulty would leave
		// nothing to play there. `from` is set to the difficulty the notes come from.
		const auto pick = [&](std::string_view instrument, int d, std::vector<std::string>& filled, int& from) -> const detail::chart_section*
		{
			for (int step = 0; step < 4; step++)
			{
				for (const int candidate : {d - step, d + step})
				{
					if (candidate < 0 || candidate > 3)
					{
						continue;
					}

					if (const auto* s = find(std::string(difficulties[candidate]) + std::string(instrument)))
					{
						if (candidate != d)
						{
							filled.push_back(std::string(difficulties[d]) + (candidate < d ? " reduced from " : " copied from ") + std::string(difficulties[candidate]));
						}

						from = candidate;
						return s;
					}
				}
			}

			return nullptr;
		};

		const auto note_filled = [&](std::string_view part, const std::vector<std::string>& filled)
		{
			if (!filled.empty())
			{
				std::string text = std::string(part) + " difficulties made:";

				for (const std::string& f : filled)
				{
					text += " " + f + ";";
				}

				text.pop_back();
				result.notes.push_back(std::move(text));
			}
		};

		// Overdrive, solos, fills and rolls come from the hardest difficulty that has the track
		const auto phrases_from = [&](std::string_view instrument) -> const detail::chart_section*
		{
			for (const std::string_view d : difficulties)
			{
				if (const auto* s = find(std::string(d) + std::string(instrument)))
				{
					return s;
				}
			}

			return nullptr;
		};

		std::vector<midi_track> parts;

		// ---- Guitar, bass and keys: the five-fret tracks. Keys have no HOPOs in Rock Band, so they get
		// no force markers; otherwise all three follow the same rules ----
		const auto five_fret = [&](std::string_view instrument, std::string_view part, std::string_view label, bool keys)
		{
			const auto* phrases = phrases_from(instrument);

			if (!phrases)
			{
				return;
			}

			detail::track_builder track;
			track.text(0, part, 0x03);
			std::vector<detail::out_note> notes;
			std::size_t taps = 0, opens_green = 0, opens_dropped = 0, opens_shifted = 0;
			std::vector<std::string> filled;

			for (int d = 0; d < 4; d++)
			{
				int from = d;
				const auto* section = pick(instrument, d, filled, from);

				if (!section)
				{
					continue;
				}

				struct chord
				{
					std::uint64_t tick = 0;
					std::uint64_t length[5]{};
					bool fret[5]{};
					bool open = false;
					std::uint64_t open_length = 0;
					bool forced = false;
					bool tap = false;
				};

				std::map<std::uint64_t, chord> chords;

				for (const chart_line& l : section->lines)
				{
					if (l.kind != "N" || l.values.empty())
					{
						continue;
					}

					const std::int64_t lane = l.values[0];
					const std::uint64_t length = l.values.size() > 1 && l.values[1] > 0 ? static_cast<std::uint64_t>(l.values[1]) : 0;
					chord& c = chords[l.tick];
					c.tick = l.tick;

					if (lane >= 0 && lane <= 4)
					{
						c.fret[lane] = true;
						c.length[lane] = std::max(c.length[lane], length);
					}
					else if (lane == 5)
					{
						c.forced = true;
					}
					else if (lane == 6)
					{
						c.tap = true;
					}
					else if (lane == 7)
					{
						c.open = true;
						c.open_length = std::max(c.open_length, length);
					}
				}

				// Flags alone at a tick (no note) mean nothing
				std::vector<chord> list;

				for (auto& [tick, c] : chords)
				{
					if (c.open || c.fret[0] || c.fret[1] || c.fret[2] || c.fret[3] || c.fret[4])
					{
						list.push_back(c);
					}
				}

				// Clone Hero's HOPO rule (Moonscraper's, as Onyx and YARG have it), with song.ini's threshold
				// as YARG reads it (hopo_threshold; 65 ticks at 192 per beat by default): one note, no further
				// than that after the previous one, and not the same colours as it (so a note after a chord
				// counts, even one of the chord's) is a HOPO; a chord is not. The forced flag flips that; a
				// tap is always a HOPO here.
				//
				// Sustains follow Onyx's Rock Band rule, since the game cannot hold one fret while another
				// is played: a chord holds as long as its longest note, ends 1/8 beat before the next one,
				// and is not a sustain at all if that leaves less than 3/8 beat.
				std::vector<detail::guitar_instant> instants;
				std::uint8_t previous_colours = 0;

				for (std::size_t i = 0; i < list.size(); i++)
				{
					const chord& c = list[i];
					detail::guitar_instant g;
					std::uint8_t colours = 0;
					std::uint64_t length = 0;

					for (int f = 0; f < 5; f++)
					{
						if (c.fret[f])
						{
							colours |= static_cast<std::uint8_t>(1 << f);
							g.frets.push_back(f);
							length = std::max(length, c.length[f]);
						}
					}

					if (c.open)
					{
						colours |= 0x80;

						if (g.frets.empty())
						{
							g.frets.push_back(-1);
							length = c.open_length;
						}
						else
						{
							opens_dropped += from == d ? 1 : 0;
						}
					}

					int count = 0;

					for (int b = 0; b < 8; b++)
					{
						count += (colours >> b) & 1;
					}

					const bool natural = i > 0 && count == 1 && c.tick - list[i - 1].tick <= hopo_ticks && colours != previous_colours;
					g.hopo = c.tap || (natural != c.forced);
					previous_colours = colours;
					taps += c.tap && from == d ? 1 : 0;

					g.at = out(c.tick);
					g.next = i + 1 < list.size() ? out(list[i + 1].tick) : g.at + detail::short_note;

					if (length)
					{
						std::uint32_t held = out(c.tick + length) - g.at;

						if (i + 1 < list.size())
						{
							held = std::min(held, g.next - g.at > 60 ? g.next - g.at - 60 : 0);
						}

						g.length = held >= 180 ? held : 0;
					}

					saw_note(c.tick, length);
					instants.push_back(std::move(g));
				}

				// Counted once, on the difficulty the notes belong to
				const auto [opens, shifted] = detail::shift_open_notes(instants);
				opens_green += from == d ? opens : 0;
				opens_shifted += from == d ? shifted : 0;

				if (from < d)
				{
					instants = detail::reduce_five_fret(instants, d);
				}

				for (const detail::guitar_instant& g : instants)
				{
					for (const int f : g.frets)
					{
						notes.push_back({g.at, g.length, static_cast<std::uint8_t>(bases[d] + f)});
					}

					// Every guitar or bass note gets a force marker, so the game's own HOPO rule never decides
					if (!keys)
					{
						const std::uint32_t marker = std::clamp<std::uint32_t>(g.next - g.at, 1, detail::short_note);
						track.note(g.at, marker, static_cast<std::uint8_t>(bases[d] + (g.hopo ? 5 : 6)));
					}
				}
			}

			detail::add_notes(track, std::move(notes));

			std::uint64_t solo_start = UINT64_MAX;

			for (const chart_line& l : phrases->lines)
			{
				if (l.kind == "S" && l.values.size() > 1 && l.values[0] == 2 && l.values[1] > 0)
				{
					track.note(out(l.tick), out(l.tick + static_cast<std::uint64_t>(l.values[1])) - out(l.tick), 116);
				}
				else if (l.kind == "E" && l.text == "solo")
				{
					solo_start = l.tick;
				}
				else if (l.kind == "E" && l.text == "soloend" && solo_start != UINT64_MAX)
				{
					track.note(out(solo_start), out(l.tick) - out(solo_start), 103);
					solo_start = UINT64_MAX;
				}
			}

			note_filled(label, filled);

			if (taps && !keys)
			{
				result.notes.push_back(std::string(label) + ": " + std::to_string(taps) + " tap note(s) made forced HOPOs");
			}

			if (opens_green || opens_dropped)
			{
				result.notes.push_back(std::string(label) + ": " + std::to_string(opens_green) + " open note(s) made green (" + std::to_string(opens_shifted) + " note(s) around them moved up a lane to keep their shape), " + std::to_string(opens_dropped) + " under a chord dropped");
			}

			parts.push_back(track.build());
		};

		five_fret("Single", "PART GUITAR", "guitar", false);
		five_fret("DoubleBass", "PART BASS", "bass", false);
		five_fret("Keyboard", "PART KEYS", "keys", true);

		// ---- Drums ----
		if (const auto* phrases = phrases_from("Drums"))
		{
			// 5-lane or not as YARG decides it (SongEntry.IniBase.cs, ScanDrums): song.ini's five_lane_drums when
			// set, else whichever comes first in the drum sections, in file order: a lane-5 note (5-lane) or a
			// cymbal flag (pro)
			bool five_lane = options.five_lane_drums > 0;
			bool decided = options.five_lane_drums >= 0;
			bool flags = false;

			for (const detail::chart_section& section : sections)
			{
				if (std::none_of(std::begin(difficulties), std::end(difficulties), [&](std::string_view d) { return section.name == std::string(d) + "Drums"; }))
				{
					continue;
				}

				for (const chart_line& l : section.lines)
				{
					if (l.kind == "N" && !l.values.empty())
					{
						if (l.values[0] == 5 && !decided)
						{
							five_lane = true;
							decided = true;
						}

						if (l.values[0] >= 66 && l.values[0] <= 68)
						{
							flags = true;
							decided = true;
						}
					}
				}
			}

			std::size_t lane5_green = 0, lane5_blue = 0, lane5_dropped = 0, lane5_same = 0;

			const bool pro = five_lane || options.pro_drums || flags;
			detail::track_builder track;
			track.text(0, "PART DRUMS", 0x03);

			for (int d = 0; d < 4; d++)
			{
				track.text(0, "[mix " + std::to_string(d) + " drums" + std::to_string(options.drum_mix) + "]");
			}

			std::vector<detail::out_note> notes;
			std::map<std::uint32_t, int> toms[3];    // out tick -> 1 tom / 2 cymbal, per yellow, blue, green
			std::map<std::uint32_t, bool> lane_ticks[3]; // every note tick per lane, to keep markers short of the next
			std::size_t moved = 0, dropped = 0;
			std::vector<std::string> filled;

			for (int d = 0; d < 4; d++)
			{
				int from = d;
				const auto* section = pick("Drums", d, filled, from);

				if (!section)
				{
					continue;
				}

				struct hit
				{
					bool lane[6]{};
					bool cymbal[3]{};
					bool double_kick = false;
				};

				std::map<std::uint64_t, hit> hits;

				for (const chart_line& l : section->lines)
				{
					if (l.kind != "N" || l.values.empty())
					{
						continue;
					}

					hit& h = hits[l.tick];
					const std::int64_t n = l.values[0];

					if (n >= 0 && n <= 5)
					{
						h.lane[n] = true;
					}
					else if (n == 32)
					{
						h.double_kick = true;
					}
					else if (n >= 66 && n <= 68)
					{
						h.cymbal[n - 66] = true;
					}
				}

				std::vector<detail::drum_instant> instants;

				for (auto& [tick, h] : hits)
				{
					// Rock Band lanes 0-4 (kick, red, yellow, blue, green) and whether 2-4 are toms
					bool lane[5]{h.lane[0], h.lane[1], false, false, false};
					int kind[3]{}; // 1 tom, 2 cymbal

					if (five_lane)
					{
						// 5-lane, as Onyx (Drums.hs, fiveToPro) and YARG (MoonSongLoader.Drums.cs) map it, and as
						// map_five_lane_drums does for a notes.mid: yellow cymbal, blue tom, green tom, and
						// orange to the green cymbal, or to the blue one when a green tom and no blue tom shares
						// its instant. A green tom left without a lane (blue, orange and green together) is dropped.
						if (h.lane[2])
						{
							lane[2] = true;
							kind[0] = 2;
						}

						if (h.lane[3])
						{
							lane[3] = true;
							kind[1] = 1;
						}

						if (h.lane[4])
						{
							const int to = h.lane[5] && !h.lane[3] ? 3 : 4;
							lane[to] = true;
							kind[to - 2] = 2;
							moved += to == 3 ? 1 : 0;
						}

						if (h.lane[5])
						{
							if (!lane[4])
							{
								lane[4] = true;
								kind[2] = 1;
							}
							else
							{
								dropped++;
							}
						}
					}
					else
					{
						for (int i = 0; i < 3; i++)
						{
							lane[2 + i] = h.lane[2 + i];
							// Unflagged is a tom. A chart that is not pro has no flags, so all of its yellow, blue
							// and green notes are toms: what Onyx writes for Rock Band (Mode.hs, "for RB3 we
							// want to mark all notes as tom"), and what plays like plain drums on the pads.
							kind[i] = !lane[2 + i] ? 0 : h.cymbal[i] ? 2 : 1;
						}

						// A lane-5 note when the drums are not 5-lane, as YARG reads it (ChartReader.cs and
						// MoonChart.cs, ResolveProDrumsGreenNotes): the green tom, and once a cymbal flag makes
						// the chart pro, one beside a green becomes a blue tom, or is dropped beside a blue too.
						// Without flags a green is a tom already, so one beside it is the same note.
						if (h.lane[5])
						{
							const bool counted = from == d;

							if (!h.lane[4])
							{
								lane[4] = true;
								kind[2] = 1;
								lane5_green += counted;
							}
							else if (!flags)
							{
								lane5_same += counted;
							}
							else if (h.lane[3])
							{
								lane5_dropped += counted;
							}
							else
							{
								lane[3] = true;
								kind[1] = 1;
								lane5_blue += counted;
							}
						}
					}

					detail::drum_instant inst;
					inst.at = out(tick);
					inst.double_kick = h.double_kick;

					for (int i = 0; i < 5; i++)
					{
						inst.lane[i] = lane[i];
					}

					for (int i = 0; i < 3; i++)
					{
						inst.kind[i] = kind[i];
					}

					if (lane[0] || lane[1] || lane[2] || lane[3] || lane[4] || h.double_kick)
					{
						saw_note(tick, 0);
						instants.push_back(inst);
					}
				}

				if (from < d)
				{
					instants = detail::reduce_drums(instants, d);
				}

				for (const detail::drum_instant& inst : instants)
				{
					for (int i = 0; i < 5; i++)
					{
						if (inst.lane[i])
						{
							notes.push_back({inst.at, 0, static_cast<std::uint8_t>(bases[d] + i)});
						}
					}

					if (inst.double_kick)
					{
						notes.push_back({inst.at, 0, static_cast<std::uint8_t>(d == 0 ? 95 : bases[d])});
					}

					for (int i = 0; i < 3; i++)
					{
						if (inst.kind[i])
						{
							lane_ticks[i][inst.at] = true;
							toms[i].emplace(inst.at, inst.kind[i]); // the hardest difficulty decides a shared tick
						}
					}
				}
			}

			detail::add_notes(track, std::move(notes));

			// Tom markers (110-112) on each tom tick, kept short of that lane's next note
			for (int i = 0; i < 3; i++)
			{
				for (const auto& [at, kind] : toms[i])
				{
					if (kind != 1)
					{
						continue;
					}

					const auto next = lane_ticks[i].upper_bound(at);
					const std::uint32_t limit = next == lane_ticks[i].end() ? detail::short_note : next->first - at;
					track.note(at, std::clamp<std::uint32_t>(limit, 1, detail::short_note), static_cast<std::uint8_t>(110 + i));
				}
			}

			for (const chart_line& l : phrases->lines)
			{
				if (l.kind != "S" || l.values.size() < 2 || l.values[1] <= 0)
				{
					continue;
				}

				const std::uint32_t at = out(l.tick);
				const std::uint32_t length = out(l.tick + static_cast<std::uint64_t>(l.values[1])) - at;

				switch (l.values[0])
				{
				case 2: track.note(at, length, 116); break;
				case 64: for (std::uint8_t p = 120; p <= 124; p++) track.note(at, length, p); break;
				case 65: track.note(at, length, 126); break;
				case 66: track.note(at, length, 127); break;
				default: break;
				}
			}

			note_filled("drums", filled);

			if (five_lane)
			{
				result.notes.push_back("5-lane drums mapped to 4 lanes (orange to the green cymbal, " + std::to_string(moved) + " beside a green tom to the blue one); " + std::to_string(dropped) + " green tom(s) dropped");
			}
			else if (!pro)
			{
				result.notes.push_back("drums are not pro: yellow, blue and green are all toms");
			}

			if (lane5_green + lane5_blue + lane5_dropped + lane5_same)
			{
				result.notes.push_back("drums are 4-lane with notes on lane 5, read as YARG reads them: " + std::to_string(lane5_green) + " green tom(s), " +
					std::to_string(lane5_blue) + " beside a green made blue toms, " + std::to_string(lane5_dropped) + " beside a green and a blue dropped, " +
					std::to_string(lane5_same) + " the same note as a green tom");
			}

			parts.push_back(track.build());
		}

		if (parts.empty() || first_note == UINT64_MAX)
		{
			result.error = "no guitar, bass, keys or drum notes";
			return result;
		}

		const std::pair<std::string_view, std::string_view> unconverted[]{{"DoubleRhythm", "rhythm guitar"}, {"DoubleGuitar", "co-op lead guitar"}, {"GHLGuitar", "six-fret guitar"}, {"GHLBass", "six-fret bass"}};

		for (const auto& [suffix, what] : unconverted)
		{
			if (phrases_from(suffix))
			{
				result.notes.push_back(std::string(what) + " is not converted (Rock Band has no part for it)");
			}
		}

		// Song structure: music_start at the measure of the first note, music_end at the measure after
		// the last note ends, end one measure later; BEAT marks every beat until then
		const auto measures = measures_until(last_end);
		std::uint64_t music_start = 0, music_end = 0, end = 0;

		for (std::size_t i = 0; i < measures.size(); i++)
		{
			if (measures[i].first <= first_note)
			{
				music_start = measures[i].first;
			}

			if (!music_end && measures[i].first >= last_end)
			{
				music_end = measures[i].first;
				end = i + 1 < measures.size() ? measures[i + 1].first : music_end + (measures[i].second->numerator * res * 4 >> measures[i].second->denominator_exp);
			}
		}

		if (!music_end)
		{
			music_end = last_end;
			end = last_end + res * 4;
		}

		// The song runs to the last beat of its audio, as Onyx's builds do, rather than stopping an outro
		if (options.audio_seconds > seconds_at(end))
		{
			std::uint64_t audio_end = end;

			while (seconds_at(audio_end + res) <= options.audio_seconds)
			{
				audio_end += res;
			}

			for (const auto& [start, sig] : measures_until(audio_end))
			{
				const std::uint64_t beat_length = std::max<std::uint64_t>(1, res * 4 >> sig->denominator_exp);

				for (std::uint32_t b = 0; b < sig->numerator; b++)
				{
					const std::uint64_t tick = start + b * beat_length;

					if (tick > end && seconds_at(tick) <= options.audio_seconds)
					{
						end = tick;
					}
				}
			}
		}

		// ---- Vocals, from the lyrics ----
		// A .chart's lyrics ([Events] "lyric ...") carry no pitch, so they become Rock Band's unpitched
		// ("talky") syllables: the lyric marked '#' after any joining '-' or '=' (as 1,090 official
		// syllables write "ma-#" and none "ma#-"), kept if already '#' or '^', a trailing '*' read as '#'.
		// Rich-text tags go, '_' and the section sign become spaces, and the display marks '%', '/' and
		// '$' go (YARG.Core LyricSymbols.cs, MIT, read for what each means). A "+" (a pitch slide)
		// lengthens the syllable before it. Each syllable is a note on one pitch (60) from its lyric to the
		// next one or the phrase's end, less a 32nd, at most a beat. Phrases (note 105) run from each
		// phrase_start to the next phrase_start or phrase_end; a chart with lyrics and no phrase_start gets
		// one wherever two syllables are more than two beats apart. Lyrics outside every phrase, a second
		// lyric at one tick, and phrases from [end] on, are dropped.
		if (const auto* ev = find("Events"))
		{
			struct syllable
			{
				std::uint64_t tick;
				std::string text;
			};

			std::vector<syllable> lyrics;
			std::vector<std::uint64_t> starts, stops;

			for (const chart_line& l : ev->lines)
			{
				if (l.kind != "E")
				{
					continue;
				}

				if (l.text.substr(0, 6) == "lyric ")
				{
					std::string t = strip_rich_text(l.text.substr(6));

					for (std::size_t at = 0; (at = t.find("\xC2\xA7", at)) != std::string::npos;)
					{
						t.replace(at, 2, " ");
					}

					std::replace(t.begin(), t.end(), '_', ' ');
					std::erase_if(t, [](char c) { return c == '%' || c == '/' || c == '$'; });

					while (!t.empty() && t.front() == ' ')
					{
						t.erase(t.begin());
					}

					while (!t.empty() && t.back() == ' ')
					{
						t.pop_back();
					}

					if (!t.empty())
					{
						lyrics.push_back({l.tick, std::move(t)});
					}
				}
				else if (l.text == "phrase_start")
				{
					starts.push_back(l.tick);
				}
				else if (l.text == "phrase_end")
				{
					stops.push_back(l.tick);
				}
			}

			std::stable_sort(lyrics.begin(), lyrics.end(), [](const syllable& x, const syllable& y) { return x.tick < y.tick; });
			std::sort(starts.begin(), starts.end());
			std::sort(stops.begin(), stops.end());

			// Phrases as [start, stop) in chart ticks
			std::vector<std::pair<std::uint64_t, std::uint64_t>> phrases;
			const std::uint64_t beat = res;

			if (!lyrics.empty() && starts.empty())
			{
				std::uint64_t from = lyrics.front().tick;

				for (std::size_t i = 1; i <= lyrics.size(); i++)
				{
					if (i == lyrics.size() || lyrics[i].tick - lyrics[i - 1].tick > 2 * beat)
					{
						phrases.emplace_back(from, lyrics[i - 1].tick + beat);

						if (i < lyrics.size())
						{
							from = lyrics[i].tick;
						}
					}
				}
			}

			for (std::size_t i = 0; i < starts.size(); i++)
			{
				if (i && starts[i] == starts[i - 1])
				{
					continue;
				}

				std::uint64_t stop = UINT64_MAX;

				if (const auto next = std::upper_bound(starts.begin(), starts.end(), starts[i]); next != starts.end())
				{
					stop = *next;
				}

				if (const auto it = std::upper_bound(stops.begin(), stops.end(), starts[i]); it != stops.end())
				{
					stop = std::min(stop, *it);
				}

				if (stop == UINT64_MAX)
				{
					// The last phrase, left open: a beat past its last syllable
					std::uint64_t last = starts[i];

					for (const syllable& y : lyrics)
					{
						if (y.tick >= starts[i])
						{
							last = y.tick;
						}
					}

					stop = last + beat;
				}

				phrases.emplace_back(starts[i], stop);
			}

			std::erase_if(phrases, [&](const auto& ph) { return ph.first >= end || ph.second <= ph.first; });

			for (auto& ph : phrases)
			{
				ph.second = std::min(ph.second, end);
			}

			detail::track_builder vocals;
			vocals.text(0, "PART VOCALS", 0x03);
			std::size_t used = 0, dropped = 0, slides = 0, phrase_count = 0;
			constexpr std::uint32_t gap = 15, longest = 480;

			for (const auto& [from, to] : phrases)
			{
				std::vector<std::pair<std::uint64_t, std::string>> in;

				for (const syllable& y : lyrics)
				{
					if (y.tick < from || y.tick >= to)
					{
						continue;
					}

					// A slide carries the syllable before it on; it has no text of its own
					if (y.text.find('+') != std::string::npos && std::all_of(y.text.begin(), y.text.end(), [](char c) { return c == '+' || c == '-' || c == '='; }))
					{
						slides++;
						continue;
					}

					// A second lyric at one tick would overlap the first's note
					if (!in.empty() && in.back().first == y.tick)
					{
						dropped++;
						continue;
					}

					std::string t = y.text;

					if (t.back() == '*')
					{
						t.back() = '#';
					}
					else if (t.back() != '#' && t.back() != '^')
					{
						t += '#';
					}

					in.emplace_back(y.tick, std::move(t));
				}

				if (in.empty())
				{
					continue;
				}

				for (std::size_t i = 0; i < in.size(); i++)
				{
					const std::uint32_t at = out(in[i].first);
					const std::uint32_t room = out(i + 1 < in.size() ? in[i + 1].first : to) - at;
					const std::uint32_t length = std::min(longest, room > 2 * gap ? room - gap : std::max<std::uint32_t>(1, room / 2));
					vocals.text(at, in[i].second, 0x05);
					vocals.note(at, length, 60);
				}

				vocals.note(out(from), out(to) - out(from), 105);
				used += in.size();
				phrase_count++;
			}

			for (const syllable& y : lyrics)
			{
				dropped += std::none_of(phrases.begin(), phrases.end(), [&](const auto& ph) { return y.tick >= ph.first && y.tick < ph.second; });
			}

			if (used)
			{
				parts.push_back(vocals.build());
				result.notes.push_back("lyrics became an unpitched vocals part: " + std::to_string(used) + " syllable(s) in " + std::to_string(phrase_count) + " phrase(s)" +
					(starts.empty() ? " (phrases made from gaps: the chart has none)" : "") + (slides ? ", " + std::to_string(slides) + " slide(s) folded in" : "") +
					(dropped ? ", " + std::to_string(dropped) + " dropped (outside every phrase, or a second lyric at one tick)" : ""));
			}
			else if (!lyrics.empty())
			{
				result.notes.push_back("lyrics are not converted (none falls inside a phrase)");
			}
		}

		detail::track_builder events;
		events.text(0, "EVENTS", 0x03);
		events.text(out(music_start), "[crowd_normal]");
		events.text(out(music_start), "[music_start]");

		bool any_section = false;

		if (const auto* ev = find("Events"))
		{
			for (const chart_line& l : ev->lines)
			{
				if (l.kind == "E" && l.text.substr(0, 8) == "section ")
				{
					if (const std::string name = detail::section_name(l.text.substr(8)); !name.empty())
					{
						events.text(out(l.tick), "[section " + name + "]");
						any_section = true;
					}
				}

			}

		}

		// Practice mode needs sections; without any, Onyx writes the ten 10% ones Rock Band has names
		// for, each at the start of the measure it falls in
		if (!any_section)
		{
			const auto all = measures_until(end);
			const double length = seconds_at(end);
			std::uint64_t previous = UINT64_MAX;

			for (int k = 0; k < 10; k++)
			{
				std::uint64_t at = 0;

				for (const auto& [start, sig] : all)
				{
					if (start < end && seconds_at(start) <= length * k / 10)
					{
						at = start;
					}
				}

				if (at != previous)
				{
					events.text(out(at), "[prc_ugc_section_10_" + std::to_string(k * 10) + "]");
					previous = at;
				}
			}
		}

		events.text(out(music_end), "[music_end]");
		events.text(out(end), "[end]");

		detail::track_builder beat;
		beat.text(0, "BEAT", 0x03);

		for (const auto& [start, sig] : measures_until(end))
		{
			const std::uint64_t beat_length = std::max<std::uint64_t>(1, res * 4 >> sig->denominator_exp);

			for (std::uint32_t b = 0; b < sig->numerator; b++)
			{
				const std::uint64_t tick = start + b * beat_length;

				if (tick >= end)
				{
					break;
				}

				const std::uint32_t at = out(tick);
				beat.note(at, std::min<std::uint32_t>(120, (out(tick + beat_length) - at) / 2), b == 0 ? 12 : 13);
			}
		}

		// The VENUE every measured custom opens with: lighting, a post-processing look, a camera cut
		detail::track_builder venue;
		venue.text(0, "VENUE", 0x03);
		venue.text(out(music_start), "[lighting (intro)]");
		venue.text(out(music_start), "[ProFilm_a.pp]");
		venue.text(out(music_start), "[coop_all_far]");

		midi_track tempo_track;
		{
			detail::track_builder t;
			t.text(0, "TEMPO TRACK", 0x03);

			for (const signature& s : signatures)
			{
				midi_event e;
				e.tick = out(s.tick);
				e.status = 0xFF;
				e.meta_type = 0x58;
				e.data = {static_cast<std::uint8_t>(s.numerator), static_cast<std::uint8_t>(s.denominator_exp), 24, 8};
				t.items.push_back({e.tick, 1, std::move(e)});
			}

			for (const tempo& tp : tempos)
			{
				const std::uint32_t micros = static_cast<std::uint32_t>(std::clamp<std::uint64_t>((60'000'000'000ull + tp.milli_bpm / 2) / tp.milli_bpm, 1, 0xFFFFFF));
				midi_event e;
				e.tick = out(tp.tick);
				e.status = 0xFF;
				e.meta_type = 0x51;
				e.data = {static_cast<std::uint8_t>(micros >> 16), static_cast<std::uint8_t>(micros >> 8), static_cast<std::uint8_t>(micros)};
				t.items.push_back({e.tick, 1, std::move(e)});
			}

			tempo_track = t.build();
		}

		result.midi.format = 1;
		result.midi.division = 480;
		result.midi.tracks.push_back(std::move(tempo_track));

		for (midi_track& p : parts)
		{
			result.midi.tracks.push_back(std::move(p));
		}

		result.midi.tracks.push_back(events.build());
		result.midi.tracks.push_back(venue.build());
		result.midi.tracks.push_back(beat.build());
		result.end_seconds = seconds_at(end);
		return result;
	}
}
