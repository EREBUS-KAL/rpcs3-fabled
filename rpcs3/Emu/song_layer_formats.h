#pragma once

// Song layer file formats with no emulator dependencies, so they can be tested on their own:
// - reading files out of an Xbox 360 STFS package (the CON / LIVE files Rock Band customs ship in)
// - splitting and editing Rock Band DTA text

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <string_view>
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
}
