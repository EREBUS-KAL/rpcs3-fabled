#pragma once

// Song layer file formats with no emulator dependencies, so they can be tested on their own:
// - reading files out of an Xbox 360 STFS package (the CON / LIVE files Rock Band customs ship in)
// - splitting and editing Rock Band DTA text
// - building MOGGs: Ogg/Vorbis parsing, exact granules, the seek map, 0x0B counter-mode encryption (the
//   AES block function is passed in)
// - an empty lipsync milo

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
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

	// The song folder an entry's audio path names: "songs/<folder>/<folder>" -> <folder>
	inline std::string dta_song_folder(std::string_view entry)
	{
		const std::size_t at = entry.find("\"songs/");

		if (at == std::string_view::npos)
		{
			return {};
		}

		const std::size_t from = at + 7;
		const std::size_t end = entry.find_first_of("/\"", from);

		if (end == std::string_view::npos || entry[end] != '/')
		{
			return {};
		}

		return std::string(entry.substr(from, end - from));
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
			return out.length >= 4;
		}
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

	// Channels a drum layout gives the drum part: kit only (0); kick, snare, kit with the kick and snare
	// mono (1), the kick mono (2), or all stereo (3); kick mono and kit (4). 0, 2 and 3 are the counts in
	// the measured customs' songs.dta; all five match the stems' own channel counts in 278 library songs.
	inline int drum_mix_channels(int mix)
	{
		constexpr int channels[5]{2, 4, 5, 6, 3};
		return mix >= 0 && mix <= 4 ? channels[mix] : -1;
	}
}
