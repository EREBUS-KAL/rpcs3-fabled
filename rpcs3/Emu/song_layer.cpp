#include "stdafx.h"
#include "song_layer.h"
#include "song_layer_formats.h"

#include "Emu/System.h"
#include "Emu/VFS.h"
#include "Emu/system_config.h"
#include "Emu/system_utils.hpp"
#include "Crypto/aes.h"
#include "Utilities/File.h"
#include "Utilities/StrUtil.h"
#include "Utilities/Thread.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#include <Windows.h>
#else
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
extern char** environ;
#endif

// stb_image's implementation is compiled in stb_image.cpp; stb_dxt's is compiled here, its only user.
// Their own warnings are silenced the way stb_image.cpp does it (not rpcs3 code).
#define STB_DXT_IMPLEMENTATION
#ifdef _MSC_VER
#pragma warning(push, 0)
#include <stb_image.h>
#include <stb_dxt.h>
#pragma warning(pop)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include <stb_image.h>
#include <stb_dxt.h>
#pragma GCC diagnostic pop
#endif

LOG_CHANNEL(song_layer_log, "SongLayer");

namespace
{
	namespace formats = song_layer::formats;

	// Folder names of the virtual packs inside USRDIR: SONGLAYER001, SONGLAYER002, ... (Onyx names PS3
	// packs in upper-case alphanumerics too)
	constexpr std::string_view pack_dir_name = "SONGLAYER";

	// Cache folder generation: bump it whenever the MOGG encoding changes, so MOGGs built by an
	// older build are rebuilt instead of reused (v2: small Ogg pages)
	constexpr std::string_view cache_format = "v2";

	// Rock Band 3 US / EU: the DLC scan opens USRDIR/<every folder>/songs (seen in the RPCS3 log as
	// sys_fs_opendir on .../USRDIR/gen/songs, gen/songs_upgrades and gen/licenses)
	constexpr std::array<std::string_view, 2> supported_titles{"BLUS30463", "BLES00986"};

	enum class mogg_mode
	{
		v0a,  // unencrypted
		v0b,  // encrypted as above
		both, // diagnostic: every song twice, once per version (second copy's title gets " [0A]")
	};

	struct instrument
	{
		std::string_view dta;        // key in songs.dta `tracks` and `rank`
		std::string_view midi_track; // chart track whose presence makes the part exist
		std::string_view ini_diff;   // song.ini difficulty tier (0-6)
		std::array<u32, 7> ranks;    // RB3 rank value for tiers 0..6 (approximate, see the design note)
	};

	// Channel order follows Onyx's RB3 layout: drums, bass, guitar, vocals, keys, then backing, then crowd
	const std::array<instrument, 5> instruments{{
		{"drum", "PART DRUMS", "diff_drums", {1, 124, 151, 178, 242, 345, 448}},
		{"bass", "PART BASS", "diff_bass", {1, 135, 181, 228, 293, 364, 436}},
		{"guitar", "PART GUITAR", "diff_guitar", {1, 139, 176, 221, 267, 333, 409}},
		{"vocals", "PART VOCALS", "diff_vocals", {1, 132, 175, 218, 279, 353, 427}},
		{"keys", "PART KEYS", "diff_keys", {1, 153, 211, 269, 327, 385, 443}},
	}};

	constexpr std::array<u32, 7> band_ranks{1, 163, 215, 243, 267, 292, 345};

	// YARG.Core SongEntry.IniBase stem names, by the instrument they feed (bass falls back to rhythm)
	const std::map<std::string_view, std::vector<std::string_view>> instrument_stems{
		{"drum", {"drums", "drums_1", "drums_2", "drums_3", "drums_4"}},
		{"bass", {"bass"}},
		{"guitar", {"guitar"}},
		{"vocals", {"vocals", "vocals_1", "vocals_2"}},
		{"keys", {"keys"}},
	};

	constexpr std::array<std::string_view, 4> audio_extensions{".opus", ".ogg", ".mp3", ".wav"};

	// One audio input of the MOGG: a stem file or a silent mono channel for a part without audio
	// (Onyx notes RB3 freezes when a charted part owns no channel)
	struct audio_input
	{
		std::string path;   // empty: silent mono
		std::string owner;  // instrument key, "backing" or "crowd"
		u32 channels = 2;   // a stem keeps mono if it is mono, else stereo; silence is mono
		std::vector<std::string> extra; // more stems mixed into this one (drum stems that fit no layout)
	};

	struct layer_song
	{
		std::string short_name; // lower-case key; also the cache folder name for YARG songs
		std::string dir_name;   // folder and file name under songs/ (a package's own spelling)
		std::string package_path; // set for songs read from a Rock Band package (CON / LIVE)
		std::string package_mogg; // the MOGG's path inside that package
		std::string source_dir;
		std::string midi_path;     // notes.mid, served byte for byte unless midi_data is set
		std::vector<u8> midi_data; // the MIDI served instead: a converted notes.chart, or notes.mid with a lead-in or another drum layout
		u32 lead_in_ms = 0;        // silence added before the song's notes, in the MIDI
		u32 audio_delay_ms = 0;    // silence added before the audio: the lead-in less song.ini's delay
		s64 hopo_threshold = 170;  // songs.dta's natural HOPO threshold, in 480ths of a beat
		std::string art_path;      // a song folder's album.png / album.jpg
		bool album_art = false;    // gen/<short>_keep.png_ps3 was written for this entry
		std::vector<audio_input> inputs;
		std::string dta;
		std::string sort_key; // lower-case title, for the background encode order
		u64 length_ms = 0;
		bool mogg_0a = false; // this entry's MOGG is unencrypted
	};

	struct layer_state
	{
		std::mutex mutex;
		std::string pack_root; // host cache folder: songs/<dir_name>/ per song, each mounted into a small pack; ends with '/'
		std::string ffmpeg;
		std::unordered_map<std::string, layer_song> songs; // by short name
		std::unordered_map<std::string, std::shared_ptr<std::mutex>> build_locks;
		u64 cache_budget = 0; // bytes of MOGGs kept; least recently opened ones go first
		u64 free_floor = 0;   // background encoding stops below this much free space on the cache drive
	};

	// Never destroyed: a background encoder may still be waiting on ffmpeg during static destruction at exit
	layer_state& s_state = *new layer_state;
	atomic_t<bool> s_active{false};

	// Bumped by every boot, so encoders started by an earlier boot stop
	std::atomic<u64> s_generation{0};

	// Unique temporary file names, so an encoder left over from an earlier boot and a new one never
	// write the same temporary file
	std::atomic<u64> s_tmp_counter{0};

	std::string get_env_utf8(const char* name)
	{
#ifdef _WIN32
		const std::wstring wname = utf8_to_wchar(name);
		const DWORD size = GetEnvironmentVariableW(wname.c_str(), nullptr, 0);

		if (size == 0)
		{
			return {};
		}

		std::wstring value(size, L'\0');
		value.resize(GetEnvironmentVariableW(wname.c_str(), value.data(), size));
		return wchar_to_utf8(value);
#else
		const char* value = std::getenv(name);
		return value ? value : "";
#endif
	}

	std::string normalize_dir(std::string path)
	{
		for (char& c : path)
		{
			if (c == '\\')
			{
				c = '/';
			}
		}

		if (!path.empty() && !path.ends_with('/'))
		{
			path += '/';
		}

		return path;
	}

	u32 fnv1a(std::string_view text)
	{
		u32 hash = 0x811c9dc5;

		for (const char c : text)
		{
			hash ^= static_cast<u8>(c);
			hash *= 0x01000193;
		}

		return hash;
	}

	std::map<std::string, std::string> read_song_ini(const std::string& path)
	{
		std::map<std::string, std::string> result;
		const fs::file file(path);

		if (!file)
		{
			return result;
		}

		// UTF-16, UTF-8 or Latin-1, as YARG reads it
		const std::string text = formats::text_to_utf8(file.to_string());

		bool in_song = false;

		for (std::string_view line : fmt::split_sv(text, {"\n"}))
		{
			std::string trimmed = fmt::trim(std::string(line), " \t\r");

			if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
			{
				continue;
			}

			if (trimmed.front() == '[')
			{
				in_song = fmt::to_lower(trimmed) == "[song]";
				continue;
			}

			if (!in_song)
			{
				continue;
			}

			if (const usz eq = trimmed.find('='); eq != umax)
			{
				const std::string key = fmt::to_lower(fmt::trim(trimmed.substr(0, eq), " \t"));
				result[key] = fmt::trim(trimmed.substr(eq + 1), " \t");
			}
		}

		return result;
	}

	s64 ini_int(const std::map<std::string, std::string>& ini, const std::string& key, s64 fallback)
	{
		const auto found = ini.find(key);

		if (found == ini.end() || found->second.empty())
		{
			return fallback;
		}

		char* end = nullptr;
		const long long value = std::strtoll(found->second.c_str(), &end, 10);
		return end == found->second.c_str() ? fallback : value;
	}

	// A song.ini time in ms: `ms_key` when it holds a number, else `seconds_key` in seconds, else -1
	s64 ini_ms(const std::map<std::string, std::string>& ini, const std::string& ms_key, const std::string& seconds_key)
	{
		if (const auto found = ini.find(ms_key); found != ini.end() && !found->second.empty())
		{
			char* end = nullptr;
			const long long value = std::strtoll(found->second.c_str(), &end, 10);

			if (end != found->second.c_str())
			{
				return value;
			}
		}

		if (const auto found = ini.find(seconds_key); found != ini.end() && !found->second.empty())
		{
			char* end = nullptr;
			const double seconds = std::strtod(found->second.c_str(), &end);

			if (end != found->second.c_str() && std::isfinite(seconds))
			{
				return static_cast<s64>(std::clamp(seconds, -36000.0, 36000.0) * 1000.);
			}
		}

		return -1;
	}

	// song.ini's delay in ms, as YARG reads it: `delay` when set and not 0, else `delay_seconds`
	s64 ini_delay_ms(const std::map<std::string, std::string>& ini)
	{
		if (const s64 delay = ini_int(ini, "delay", 0))
		{
			return delay;
		}

		const auto found = ini.find("delay_seconds");

		if (found == ini.end() || found->second.empty())
		{
			return 0;
		}

		char* end = nullptr;
		const double seconds = std::strtod(found->second.c_str(), &end);
		return end == found->second.c_str() || !std::isfinite(seconds) ? 0 : static_cast<s64>(std::clamp(seconds, -600.0, 600.0) * 1000.);
	}

	// song.ini booleans are written "True", "true" or "1"
	bool ini_bool(const std::map<std::string, std::string>& ini, const std::string& key)
	{
		const auto found = ini.find(key);
		return found != ini.end() && (fmt::to_lower(found->second) == "true" || found->second == "1");
	}

	// song.ini's natural-HOPO settings (see formats::hopo_threshold)
	formats::hopo_settings ini_hopo(const std::map<std::string, std::string>& ini)
	{
		formats::hopo_settings out;
		out.frequency = std::max<s64>(0, ini_int(ini, "hopo_frequency", 0));

		if (const auto found = ini.find("eighthnote_hopo"); found != ini.end() && !found->second.empty())
		{
			out.eighth_note = ini_bool(ini, "eighthnote_hopo") ? 1 : 0;
		}

		if (const s64 index = ini_int(ini, "hopofreq", -1); index >= 0 && index <= 5)
		{
			out.freq_index = static_cast<int>(index);
		}

		return out;
	}

	std::string ini_str(const std::map<std::string, std::string>& ini, const std::string& key, std::string_view fallback)
	{
		const auto found = ini.find(key);
		return found == ini.end() || found->second.empty() ? std::string(fallback) : found->second;
	}

	// Duration in seconds of an Ogg Vorbis or Ogg Opus file, from its last granule position
	double ogg_duration(const std::string& path)
	{
		const fs::file file(path);

		if (!file || file.size() < 64)
		{
			return 0;
		}

		std::array<u8, 64> head{};
		file.read_at(0, head.data(), head.size());

		if (std::memcmp(head.data(), "OggS", 4) != 0)
		{
			return 0;
		}

		const usz body = 27 + usz{head[26]};
		u32 rate = 0;
		u32 pre_skip = 0;

		if (body + 16 <= head.size() && head[body] == 1 && std::memcmp(head.data() + body + 1, "vorbis", 6) == 0)
		{
			rate = read_from_ptr<le_t<u32>>(head, body + 12);
		}
		else if (body + 12 <= head.size() && std::memcmp(head.data() + body, "OpusHead", 8) == 0)
		{
			rate = 48000;
			pre_skip = read_from_ptr<le_t<u16>>(head, body + 10);
		}

		if (!rate)
		{
			return 0;
		}

		const u64 tail_size = std::min<u64>(file.size(), 0x10000);
		std::vector<u8> tail(tail_size);
		file.read_at(file.size() - tail_size, tail.data(), tail_size);

		for (usz i = tail_size - 27; i-- > 0;)
		{
			if (std::memcmp(tail.data() + i, "OggS", 4) == 0)
			{
				const s64 granule = read_from_ptr<le_t<s64>>(tail, i + 6);

				if (granule > 0)
				{
					return static_cast<double>(granule - pre_skip) / rate;
				}
			}
		}

		return 0;
	}

	// 1 for a mono stem, else 2 (also when the header is not recognised: ffmpeg then makes it stereo).
	// Rock Band's drum layouts give the kick and snare mono or stereo channels, and the stems exported
	// from Rock Band songs keep those counts, so forcing every stem to stereo broke the drum layout.
	u32 stem_channels(const std::string& path)
	{
		const fs::file file(path);

		if (!file)
		{
			return 2;
		}

		std::vector<u8> head(static_cast<usz>(std::min<u64>(file.size(), 0x10000)));
		file.read_at(0, head.data(), head.size());

		if (const usz skip = formats::id3v2_size(head.data(), head.size()); skip && skip < file.size())
		{
			head.resize(static_cast<usz>(std::min<u64>(file.size() - skip, 0x10000)));
			file.read_at(skip, head.data(), head.size());
		}

		return formats::audio_channels(head.data(), head.size()) == 1 ? 1 : 2;
	}

	// Seconds of audio in a stem: Ogg from its last granule, MP3 by walking its frames; 0 otherwise
	double stem_duration(const std::string& path)
	{
		if (const double ogg = ogg_duration(path); ogg > 0)
		{
			return ogg;
		}

		const fs::file file(path);

		if (!file || file.size() > 256 * 1024 * 1024)
		{
			return 0;
		}

		const std::vector<u8> data = file.to_vector<u8>();
		const usz skip = std::min(formats::id3v2_size(data.data(), data.size()), data.size());
		return formats::mp3_duration(data.data() + skip, data.size() - skip);
	}

	std::string find_stem(const std::map<std::string, std::string>& files, std::string_view stem)
	{
		for (const std::string_view ext : audio_extensions)
		{
			if (const auto found = files.find(fmt::format("%s%s", stem, ext)); found != files.end())
			{
				return found->second;
			}
		}

		return {};
	}

	std::string dta_string(std::string_view text)
	{
		std::string result = "\"";

		for (const char c : text)
		{
			// DTA has no escape for a double quote inside a string; Harmonix files use \q
			if (c == '"')
			{
				result += "\\q";
			}
			else if (c != '\r' && c != '\n')
			{
				result += c;
			}
		}

		return result + '"';
	}

	std::string rb3_genre(std::string_view ini_genre)
	{
		static const std::map<std::string, std::string, std::less<>> genres{
			{"alternative", "alternative"}, {"blues", "blues"}, {"classical", "classical"}, {"classic rock", "classicrock"},
			{"country", "country"}, {"emo", "emo"}, {"fusion", "fusion"}, {"glam", "glam"}, {"grunge", "grunge"},
			{"hip-hop/rap", "hiphoprap"}, {"hip hop", "hiphoprap"}, {"indie rock", "indierock"}, {"jazz", "jazz"},
			{"j-rock", "jrock"}, {"latin", "latin"}, {"metal", "metal"}, {"new wave", "new_wave"}, {"novelty", "novelty"},
			{"nu-metal", "numetal"}, {"pop/dance/electronic", "popdanceelectronic"}, {"pop-rock", "poprock"},
			{"pop rock", "poprock"}, {"pop", "poprock"}, {"prog", "prog"}, {"punk", "punk"}, {"r&b/soul/funk", "rbsoulfunk"},
			{"reggae/ska", "reggaeska"}, {"rock", "rock"}, {"southern rock", "southernrock"}, {"world", "world"},
		};

		const auto found = genres.find(fmt::to_lower(ini_genre));
		return found == genres.end() ? "other" : found->second;
	}

	// One songs.dta entry. Field set follows Onyx's makeRB3DTA for a PS3 song.ini import.
	std::string make_dta(const layer_song& song, const std::map<std::string, std::string>& ini, const std::set<std::string>& parts, bool mark_0a)
	{
		std::map<std::string, std::vector<u32>> tracks;
		std::vector<u32> crowd;
		std::string pans, vols, cores;
		u32 channel = 0;

		for (const audio_input& input : song.inputs)
		{
			for (u32 i = 0; i < input.channels; i++, channel++)
			{
				if (input.owner == "crowd")
				{
					crowd.push_back(channel);
				}
				else if (input.owner != "backing")
				{
					tracks[input.owner].push_back(channel);
				}

				pans += input.channels == 1 ? " 0.0" : (i == 0 ? " -1.0" : " 1.0");
				vols += " 0.0";
				cores += " -1";
			}
		}

		std::string track_list;

		for (const instrument& inst : instruments)
		{
			if (const auto found = tracks.find(std::string(inst.dta)); found != tracks.end())
			{
				track_list += fmt::format(" (%s (", inst.dta);

				for (usz i = 0; i < found->second.size(); i++)
				{
					track_list += i ? " " : "";
					track_list += fmt::format("%d", found->second[i]);
				}

				track_list += "))";
			}
		}

		std::string rank;

		for (const instrument& inst : instruments)
		{
			u32 value = 0;

			if (parts.contains(std::string(inst.midi_track)))
			{
				value = inst.ranks[static_cast<usz>(std::clamp<s64>(ini_int(ini, std::string(inst.ini_diff), 0), 0, 6))];
			}

			rank += fmt::format(" (%s %d)", inst.dta, value);
		}

		// Pro keys: the chart has the expert pro keys track and the song has a keys part (it plays the
		// keys channels); same approximate rank table as keys
		u32 real_keys = 0;

		if (parts.contains("PART REAL_KEYS_X") && parts.contains("PART KEYS"))
		{
			real_keys = instruments[4].ranks[static_cast<usz>(std::clamp<s64>(ini_int(ini, "diff_keys_real", 0), 0, 6))];
		}

		rank += fmt::format(" (real_keys %d) (real_guitar 0) (real_bass 0)", real_keys);
		rank += fmt::format(" (band %d)", band_ranks[static_cast<usz>(std::clamp<s64>(ini_int(ini, "diff_band", 0), 0, 6))]);

		const u32 vocal_parts = parts.contains("HARM3") ? 3 : parts.contains("HARM2") ? 2 : parts.contains("PART VOCALS") ? 1 : 0;
		// The preview window, as YARG reads it from song.ini (see formats::preview_window)
		s64 preview_start = ini_ms(ini, "preview_start_time", "preview_start_seconds");
		s64 preview_end = ini_ms(ini, "preview_end_time", "preview_end_seconds");

		if (const std::string pair = ini_str(ini, "preview", ""); !pair.empty())
		{
			char* end = nullptr;
			const long long first = std::strtoll(pair.c_str(), &end, 10);
			char* end2 = nullptr;
			const long long second = end != pair.c_str() ? std::strtoll(end, &end2, 10) : 0;

			if (end != pair.c_str() && end2 && end2 != end)
			{
				preview_start = first;
				preview_end = second;
			}
		}

		const auto [preview, preview_until] = formats::preview_window(preview_start, preview_end, static_cast<s64>((song.length_ms - song.lead_in_ms) / 3), song.audio_delay_ms);
		const u32 song_id = 1'700'000'000 + fnv1a(song.short_name) % 100'000'000;
		const std::string name = formats::strip_rich_text(ini_str(ini, "name", song.short_name)) + (mark_0a ? " [0A]" : "");

		std::string out;
		out += fmt::format("(%s\n", song.short_name);
		out += fmt::format("   (name %s)\n", dta_string(name));
		out += fmt::format("   (artist %s)\n", dta_string(formats::strip_rich_text(ini_str(ini, "artist", "Unknown Artist"))));
		out += "   (master TRUE)\n";
		out += fmt::format("   (song_id %d)\n", song_id);
		out += "   (song\n";
		out += fmt::format("      (name \"songs/%s/%s\")\n", song.short_name, song.short_name);
		out += fmt::format("      (tracks (%s))\n", fmt::trim(track_list, " "));
		out += fmt::format("      (vocal_parts %d)\n", vocal_parts);
		out += fmt::format("      (pans (%s))\n", fmt::trim(pans, " "));
		out += fmt::format("      (vols (%s))\n", fmt::trim(vols, " "));
		out += fmt::format("      (cores (%s))\n", fmt::trim(cores, " "));

		if (!crowd.empty())
		{
			std::string list;

			for (const u32 c : crowd)
			{
				list += fmt::format(" %d", c);
			}

			out += fmt::format("      (crowd_channels%s)\n", list);
		}

		out += "      (drum_solo (seqs (kick.cue snare.cue tom1.cue tom2.cue crash.cue)))\n";
		out += "      (drum_freestyle (seqs (kick.cue snare.cue hat.cue ride.cue crash.cue)))\n";
		// The natural HOPO threshold (see the scan). A converted .chart forces every note, so there it
		// changes nothing.
		out += fmt::format("      (hopo_threshold %d)\n", song.hopo_threshold);
		out += "   )\n";
		out += "   (bank sfx/tambourine_bank.milo)\n";
		out += "   (drum_bank sfx/kit01_bank.milo)\n";
		out += "   (anim_tempo 32)\n";
		out += "   (song_scroll_speed 2300)\n";
		out += fmt::format("   (preview %d %d)\n", preview, preview_until);
		out += fmt::format("   (song_length %d)\n", song.length_ms);
		out += fmt::format("   (rank%s)\n", rank);
		out += fmt::format("   (genre %s)\n", rb3_genre(ini_str(ini, "genre", "")));
		out += fmt::format("   (vocal_gender %s)\n", fmt::to_lower(ini_str(ini, "vocal_gender", "male")) == "female" ? "female" : "male");
		out += "   (version 30)\n";
		out += "   (format 10)\n";
		out += fmt::format("   (album_art %s)\n", song.album_art ? "TRUE" : "FALSE");
		out += fmt::format("   (year_released %d)\n", std::clamp<s64>(ini_int(ini, "year", 2000), 1900, 2100));
		// Unrated (4) is locked on PS3 (Onyx forces 2 there), so ship "Supervision Recommended"
		out += "   (rating 2)\n";
		out += "   (game_origin ugc_plus)\n";
		out += "   (encoding utf8)\n";
		// Vocal tuning in cents, as YARG reads it from song.ini (an Int16 there)
		out += fmt::format("   (tuning_offset_cents %d)\n", std::clamp<s64>(ini_int(ini, "tuning_offset_cents", 0), -1200, 1200));
		out += "   (guide_pitch_volume -3.0)\n";

		if (const std::string album = formats::strip_rich_text(ini_str(ini, "album", "")); !album.empty())
		{
			out += fmt::format("   (album_name %s)\n", dta_string(album));
		}

		if (const s64 track = ini_int(ini, "album_track", ini_int(ini, "track", 0)); track > 0)
		{
			out += fmt::format("   (album_track_number %d)\n", track);
		}

		out += ")\n";
		return out;
	}

	// The drum part's audio. The MIDI's mix event says how the game splits the drums into channels:
	// drums0 is the whole kit in stereo, drums1-4 split kick, snare and kit (drum_mix_stems). Stems
	// named for that split get its channel counts; a .chart song gets the split its stems allow. Drum
	// stems that fit no split (a whole-kit stem next to split ones, a kick without a snare) are mixed
	// into one stereo kit and the layout becomes drums0. Without drum stems the part gets the layout's
	// channel count in silence. Returns the layout the MIDI must name, or -1 to leave it as it is.
	int add_drum_inputs(layer_song& song, const std::map<std::string, std::string>& files, const std::string& dir, std::set<std::string>& used, int layout, bool choose)
	{
		std::map<std::string, std::string> stems; // stem name -> file

		for (const std::string_view stem : instrument_stems.at("drum"))
		{
			if (const std::string file = find_stem(files, stem); !file.empty() && !used.contains(file))
			{
				stems.emplace(std::string(stem), dir + file);
				used.insert(file);
			}
		}

		if (stems.empty())
		{
			for (int i = 0; i < std::max(formats::drum_mix_channels(layout), 1); i++)
			{
				song.inputs.push_back({"", "drum", 1});
			}

			return -1;
		}

		const bool split = stems.contains("drums_1") && stems.contains("drums_2") && stems.contains("drums_3") && !stems.contains("drums");

		if (choose)
		{
			// Kick and snare keep the channel counts they have where a split allows it
			const u32 kick = stem_channels(stems["drums_1"]), snare = stem_channels(stems["drums_2"]);
			layout = !split ? 0 : kick == 1 && snare == 1 ? 1 : kick == 1 ? 2 : 3;
		}

		const bool fits = layout == 0 ? true
			: layout >= 1 && layout <= 3 ? split
			: layout == 4 ? stems.size() == 2 && stems.contains("drums_1") && stems.contains("drums_2")
			: false;

		if (!fits || layout == 0)
		{
			audio_input kit{"", "drum", 2};

			for (const auto& [stem, path] : stems)
			{
				(kit.path.empty() ? kit.path : kit.extra.emplace_back()) = path;
			}

			song.inputs.push_back(std::move(kit));
			return 0;
		}

		for (const formats::drum_stem& part : formats::drum_mix_stems(layout))
		{
			audio_input in{stems[std::string(part.stem)], "drum", part.channels};

			// The kit takes the cymbal stem too when the split has one
			if (part.stem == "drums_3" && stems.contains("drums_4"))
			{
				in.extra.push_back(stems["drums_4"]);
			}

			song.inputs.push_back(std::move(in));
		}

		return layout;
	}

	// Builds the song (MIDI, inputs, length) from one source folder; empty short_name means skipped
	layer_song scan_song(const std::string& dir, const std::string& rel_path, std::map<std::string, std::string>& ini, std::set<std::string>& parts)
	{
		layer_song song;
		std::map<std::string, std::string> files; // lower-case name -> real name

		for (auto&& entry : fs::dir(dir))
		{
			if (!entry.is_directory)
			{
				files.emplace(fmt::to_lower(entry.name), entry.name);
			}
		}

		const auto mid = files.find("notes.mid");
		const auto chart = files.find("notes.chart");

		if (mid == files.end() && chart == files.end())
		{
			song_layer_log.notice("Skipped '%s': no notes.mid or notes.chart", dir);
			return {};
		}

		ini = read_song_ini(dir + files.at("song.ini"));

		for (const char* name : {"album.png", "album.jpg", "album.jpeg"})
		{
			if (const auto art = files.find(name); art != files.end())
			{
				song.art_path = dir + art->second;
				break;
			}
		}

		// The chart as Rock Band MIDI. A notes.mid is only summarized (track names, drum layout, first
		// note) and parsed in full only if it has to change; a notes.chart (used only without a
		// notes.mid) is converted here, and again below once the stems say which drum layout to name
		// and how long the audio runs.
		formats::midi_file midi;
		formats::midi_summary summary;
		formats::chart_options chart_options;
		std::vector<u8> midi_bytes;
		std::string chart_text;

		if (mid != files.end())
		{
			song.midi_path = dir + mid->second;
			const fs::file file(song.midi_path);
			midi_bytes = file ? file.to_vector<u8>() : std::vector<u8>{};
			std::string error;

			if (!formats::summarize_midi(midi_bytes.data(), midi_bytes.size(), summary, &error))
			{
				song_layer_log.notice("Skipped '%s': notes.mid could not be read (%s)", dir, error);
				return {};
			}
		}
		else
		{
			const fs::file file(dir + chart->second);
			chart_text = file ? file.to_string() : std::string();
			chart_options.pro_drums = ini_bool(ini, "pro_drums");
			chart_options.hopo = ini_hopo(ini);
			chart_options.five_lane_drums = ini.contains("five_lane_drums") ? ini_bool(ini, "five_lane_drums") : -1;
			formats::chart_result converted = formats::chart_to_midi(chart_text, chart_options);

			if (!converted.error.empty())
			{
				song_layer_log.notice("Skipped '%s': notes.chart could not be converted (%s)", dir, converted.error);
				return {};
			}

			midi = std::move(converted.midi);
			summary = formats::summarize_midi(midi);
		}

		for (const std::string& name : summary.names)
		{
			if (!name.empty())
			{
				parts.emplace(name);
			}
		}

		// songs.dta's natural HOPO threshold, in 480ths of a beat: song.ini's hopo_frequency (in the MIDI's
		// own ticks) where it has one, eighthnote_hopo or hopofreq as YARG reads them, else Rock Band's 170.
		// The official Rock Band exports here set hopo_frequency (170 on 170 songs; 250, 90, 95 or 92 on
		// 22), presumably from their own songs.dta.
		if (const formats::hopo_settings hopo = ini_hopo(ini); hopo.frequency > 0)
		{
			song.hopo_threshold = hopo.frequency * 480 / std::max<s64>(1, summary.division);
		}
		else if (hopo.eighth_note >= 0 || hopo.freq_index >= 0)
		{
			song.hopo_threshold = formats::hopo_threshold(hopo, 480, false);
		}

		if (song.hopo_threshold <= 0 || song.hopo_threshold > 1920)
		{
			song.hopo_threshold = 170;
		}

		std::set<std::string> used;
		int drum_layout = -1; // set when the MIDI has to name another drum layout

		const auto add_stem = [&](std::string_view stem, std::string_view owner)
		{
			if (const std::string file = find_stem(files, stem); !file.empty() && !used.contains(file))
			{
				used.insert(file);
				song.inputs.push_back({dir + file, std::string(owner), stem_channels(dir + file)});
				return true;
			}

			return false;
		};

		for (const instrument& inst : instruments)
		{
			if (!parts.contains(std::string(inst.midi_track)))
			{
				continue;
			}

			if (inst.dta == "drum")
			{
				const int layout = chart_text.empty() ? summary.drum_mix : chart_options.drum_mix;

				if (const int chosen = add_drum_inputs(song, files, dir, used, layout, !chart_text.empty()); chosen >= 0 && chosen != layout)
				{
					drum_layout = chosen;
				}

				continue;
			}

			bool any = false;

			for (const std::string_view stem : instrument_stems.at(inst.dta))
			{
				any |= add_stem(stem, inst.dta);
			}

			if (inst.dta == "bass" && !any)
			{
				any = add_stem("rhythm", "bass");
			}

			if (!any)
			{
				song.inputs.push_back({"", std::string(inst.dta), 1});
			}
		}

		// Everything else that is not crowd plays all the time
		for (const std::string_view stem : {"song", "rhythm", "guitar", "bass", "keys", "vocals", "vocals_1", "vocals_2", "drums", "drums_1", "drums_2", "drums_3", "drums_4"})
		{
			add_stem(stem, "backing");
		}

		const bool has_audio = std::any_of(song.inputs.begin(), song.inputs.end(), [](const audio_input& in) { return !in.path.empty(); });

		if (!has_audio)
		{
			song_layer_log.notice("Skipped '%s': no audio stems", dir);
			return {};
		}

		add_stem("crowd", "crowd");

		double audio_seconds = static_cast<double>(ini_int(ini, "song_length", 0)) / 1000.;

		for (const audio_input& in : song.inputs)
		{
			if (!in.path.empty())
			{
				audio_seconds = std::max(audio_seconds, stem_duration(in.path));
			}

			for (const std::string& path : in.extra)
			{
				audio_seconds = std::max(audio_seconds, stem_duration(path));
			}
		}

		// song.ini's delay puts the notes that far behind the audio (see formats::delay_lead_in); below,
		// times are on the chart's clock, where the audio ends `delay` earlier
		const s64 delay_ms = ini_delay_ms(ini);
		const double chart_audio_seconds = audio_seconds - static_cast<double>(delay_ms) / 1000.;
		double length = chart_audio_seconds;

		if (!chart_text.empty())
		{
			chart_options.drum_mix = drum_layout >= 0 ? drum_layout : chart_options.drum_mix;
			chart_options.audio_seconds = chart_audio_seconds;
			formats::chart_result converted = formats::chart_to_midi(chart_text, chart_options);
			midi = std::move(converted.midi);
			summary.first_note_seconds = formats::midi_first_note_seconds(midi);
			length = std::max(length, converted.end_seconds);
			song_layer_log.notice("'%s': notes.chart converted to Rock Band MIDI%s%s", dir, converted.notes.empty() ? "" : ": ", fmt::merge(converted.notes, "; "));
		}

		// Rock Band needs time before the first note: whole seconds of silence until it is 2.6 s in
		u32 lead_in = 0;

		if (chart_text.empty())
		{
			// What notes.mid needs (resolution, BEAT / EVENTS, drum layout, VENUE, lead-in): see
			// prepare_notes_mid. Nothing to change leaves midi_data empty, so the file is served as it is.
			formats::prepare_options options;
			options.drum_layout = drum_layout;
			options.audio_seconds = chart_audio_seconds;
			options.min_lead_in = formats::delay_lead_in(delay_ms);
			options.legacy_star_power = ini_int(ini, "multiplier_note", 116) == 103; // as YARG reads it (see move_legacy_star_power)
			options.five_lane = ini.contains("five_lane_drums") ? ini_bool(ini, "five_lane_drums") : -1;
			options.hopo_threshold = static_cast<u32>(song.hopo_threshold);
			formats::prepared_midi prepared = formats::prepare_notes_mid(midi_bytes, summary, options);

			if (!prepared.skip.empty())
			{
				song_layer_log.notice("Skipped '%s': %s", dir, prepared.skip);
				return {};
			}

			for (const std::string& line : prepared.log)
			{
				song_layer_log.notice("'%s': %s", dir, line);
			}

			lead_in = prepared.lead_in;
			song.midi_data = std::move(prepared.data);
		}
		else
		{
			lead_in = std::max(formats::lead_in_seconds(summary.first_note_seconds), formats::delay_lead_in(delay_ms));

			if (lead_in)
			{
				formats::pad_midi_start(midi, lead_in);

				if (lead_in == formats::lead_in_seconds(summary.first_note_seconds))
				{
					song_layer_log.notice("'%s': the first note is %.3f s in, so %d s of silence go before the song", dir, summary.first_note_seconds, lead_in);
				}
			}

			song.midi_data = formats::write_midi(midi);
		}

		song.lead_in_ms = lead_in * 1000;
		song.audio_delay_ms = formats::audio_delay_ms(lead_in, delay_ms);

		if (delay_ms)
		{
			song_layer_log.notice("'%s': song.ini's delay is %d ms, so the notes start %d s into the song and the audio %d ms", dir, delay_ms, lead_in, song.audio_delay_ms);
		}

		// libvorbis via ffmpeg reorders 3..8 channel streams into Vorbis speaker order, which would
		// scramble the instrument channels: pad those up to 9 with silent backing channels
		u32 channels = 0;

		for (const audio_input& in : song.inputs)
		{
			channels += in.channels;
		}

		while (channels >= 3 && channels <= 8)
		{
			song.inputs.push_back({"", "backing", 1});
			channels++;
		}

		song.length_ms = static_cast<u64>(length * 1000.) + song.lead_in_ms;
		song.source_dir = dir;
		song.short_name = fmt::format("sl%08x", fnv1a(fmt::to_lower(rel_path)));
		return song;
	}

	// Rock Band packages usually have no extension ("..._rb3con"), so every file whose extension does
	// not say it is something else is checked for the STFS magic
	bool may_be_package(std::string_view name)
	{
		static const std::set<std::string, std::less<>> other_types{"ogg", "opus", "mp3", "wav", "flac", "mid", "midi", "ini", "chart", "sng",
			"png", "jpg", "jpeg", "bmp", "txt", "json", "zip", "rar", "7z", "mogg", "dta", "xml", "pdf", "exe", "dll", "md", "webm", "mp4", "mkv",
			"avi", "lnk", "url", "nfo", "db", "yarg", "yargsong", "edat", "pkg"};

		const usz dot = name.find_last_of('.');
		return dot == umax || !other_types.contains(fmt::to_lower(name.substr(dot + 1)));
	}

	bool is_package(const std::string& path)
	{
		const fs::file file(path);
		char magic[4]{};
		return file && file.read_at(0, magic, 4) == 4 && (std::memcmp(magic, "CON ", 4) == 0 || std::memcmp(magic, "LIVE", 4) == 0);
	}

	// Collects folders holding a song.ini (YARG / Clone Hero songs), Clone Hero .sng files and Rock Band
	// package files
	void scan_folder(const std::string& root, const std::string& dir, const std::string& rel, u32 depth, std::vector<std::string>& out, std::vector<std::string>& packages, std::vector<std::string>& sngs)
	{
		if (depth > 8)
		{
			return;
		}

		bool has_ini = false;
		std::vector<std::string> subdirs;

		for (auto&& entry : fs::dir(root + dir))
		{
			if (entry.name == "." || entry.name == "..")
			{
				continue;
			}

			if (entry.is_directory)
			{
				if (!entry.name.starts_with('.'))
				{
					subdirs.push_back(entry.name);
				}
			}
			else if (fmt::to_lower(entry.name) == "song.ini")
			{
				has_ini = true;
			}
			else if (entry.name.size() > 4 && fmt::to_lower(entry.name.substr(entry.name.size() - 4)) == ".sng")
			{
				sngs.push_back(dir + entry.name);
			}
			else if (may_be_package(entry.name) && is_package(root + dir + entry.name))
			{
				packages.push_back(dir + entry.name);
			}
		}

		if (has_ini)
		{
			out.push_back(rel);
			return;
		}

		for (const std::string& sub : subdirs)
		{
			scan_folder(root, dir + sub + '/', rel.empty() ? sub : rel + '/' + sub, depth + 1, out, packages, sngs);
		}
	}

	// Unpacks a Clone Hero .sng (see formats::parse_sng) into the folder `dst`: song.ini from its
	// metadata, then each of its files. Skipped when `dst` already holds this .sng (a stamp records its
	// size and time), and refused when the files would leave less than `free_floor` bytes free.
	bool unpack_sng(const std::string& src, const std::string& dst, u64 free_floor)
	{
		fs::stat_t info{};

		if (!fs::get_stat(src, info))
		{
			return false;
		}

		const std::string stamp_path = dst + ".sng-source";
		const std::string stamp = fmt::format("%d %d\n", info.size, info.mtime);

		if (const fs::file old(stamp_path); old && old.to_string() == stamp)
		{
			return true;
		}

		const fs::file file(src);
		formats::sng_index index;
		std::string error;

		if (!file || !formats::parse_sng([&](u64 offset, void* buffer, usz size) { return file.read_at(offset, buffer, size) == size; }, file.size(), index, &error))
		{
			song_layer_log.notice("Skipped '%s': %s", src, file ? error : "it could not be opened");
			return false;
		}

		u64 total = 0;

		for (const formats::sng_entry& e : index.files)
		{
			total += e.size;
		}

		fs::create_path(dst);

		if (fs::device_stat device{}; fs::statfs(dst, device) && device.avail_free < total + free_floor)
		{
			song_layer_log.warning("Skipped '%s': unpacking its %d MB would leave less than %d MB free (RPCS3_SONG_LAYER_FREE_MB)", src, total >> 20, free_floor >> 20);
			return false;
		}

		fs::remove_all(dst, false);

		if (!fs::write_file(dst + "song.ini", fs::rewrite, formats::sng_song_ini(index)))
		{
			song_layer_log.error("Could not write '%s' (%s)", dst + "song.ini", fs::g_tls_error);
			return false;
		}

		std::vector<u8> buffer(1 << 20);

		for (const formats::sng_entry& e : index.files)
		{
			const std::string path = dst + e.name;
			fs::create_path(fs::get_parent_dir(path));
			const fs::file out(path, fs::rewrite);

			if (!out)
			{
				song_layer_log.error("Could not write '%s' (%s)", path, fs::g_tls_error);
				return false;
			}

			for (u64 at = 0; at < e.size;)
			{
				const usz size = static_cast<usz>(std::min<u64>(buffer.size(), e.size - at));

				if (file.read_at(e.offset + at, buffer.data(), size) != size)
				{
					song_layer_log.notice("Skipped '%s': it is shorter than its index says", src);
					return false;
				}

				formats::sng_unmask(buffer.data(), size, index.mask, at);

				if (out.write(buffer.data(), size) != size)
				{
					song_layer_log.error("Could not write '%s' (%s)", path, fs::g_tls_error);
					return false;
				}

				at += size;
			}
		}

		// The stamp goes last, so an unpacking cut short is redone next time
		if (!fs::write_file(stamp_path, fs::rewrite, stamp))
		{
			return false;
		}

		song_layer_log.notice("Unpacked '%s' (%d files, %d MB)", src, index.files.size(), total >> 20);
		return true;
	}

	std::string quote_arg(const std::string& arg)
	{
		// Windows command-line quoting (CommandLineToArgvW rules); also what posix_spawn gets unquoted
		std::string result = "\"";
		usz backslashes = 0;

		for (const char c : arg)
		{
			if (c == '\\')
			{
				backslashes++;
				continue;
			}

			if (c == '"')
			{
				result.append(backslashes * 2 + 1, '\\');
			}
			else
			{
				result.append(backslashes, '\\');
			}

			backslashes = 0;
			result += c;
		}

		result.append(backslashes * 2, '\\');
		return result + '"';
	}

	// Runs a program and waits; stderr goes to log_path. Returns the exit code, or -1 if it did not start.
	// background: run it below normal priority, so it does not compete with the emulator.
	int run_process(const std::vector<std::string>& args, const std::string& log_path, bool background)
	{
#ifdef _WIN32
		// Every child goes into one job that is closed when RPCS3 exits, so no encode outlives it
		static const HANDLE job = []() -> HANDLE
		{
			const HANDLE handle = CreateJobObjectW(nullptr, nullptr);

			if (handle)
			{
				JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
				limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
				SetInformationJobObject(handle, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
			}

			return handle;
		}();

		std::string cmdline;

		for (const std::string& arg : args)
		{
			cmdline += (cmdline.empty() ? "" : " ") + quote_arg(arg);
		}

		SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
		const HANDLE log = CreateFileW(utf8_to_wchar(log_path).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

		STARTUPINFOW si{};
		si.cb = sizeof(si);
		si.dwFlags = STARTF_USESTDHANDLES;
		si.hStdInput = INVALID_HANDLE_VALUE;
		si.hStdOutput = log;
		si.hStdError = log;

		PROCESS_INFORMATION pi{};
		std::wstring wcmd = utf8_to_wchar(cmdline);

		const DWORD flags = CREATE_NO_WINDOW | (background ? BELOW_NORMAL_PRIORITY_CLASS : 0);
		const BOOL ok = CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, log != INVALID_HANDLE_VALUE, flags, nullptr, nullptr, &si, &pi);

		if (log != INVALID_HANDLE_VALUE)
		{
			CloseHandle(log);
		}

		if (!ok)
		{
			song_layer_log.error("Could not start '%s' (error %d)", args[0], GetLastError());
			return -1;
		}

		if (job)
		{
			AssignProcessToJobObject(job, pi.hProcess);
		}

		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD code = 0;
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return static_cast<int>(code);
#else
		std::vector<char*> argv;

		for (const std::string& arg : args)
		{
			argv.push_back(const_cast<char*>(arg.c_str()));
		}

		argv.push_back(nullptr);

		posix_spawn_file_actions_t actions;
		posix_spawn_file_actions_init(&actions);
		posix_spawn_file_actions_addopen(&actions, 1, log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
		posix_spawn_file_actions_adddup2(&actions, 1, 2);

		pid_t pid = 0;
		const int err = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
		posix_spawn_file_actions_destroy(&actions);

		if (err)
		{
			song_layer_log.error("Could not start '%s' (error %d)", args[0], err);
			return -1;
		}

		if (background)
		{
			setpriority(PRIO_PROCESS, pid, 10);
		}

		int status = 0;
		waitpid(pid, &status, 0);
		return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
	}

	std::array<u8, 16> make_mogg_iv(u32 seed)
	{
		std::array<u8, 16> iv{};

		for (u32 i = 4; i < 16; i++)
		{
			iv[i] = static_cast<u8>(fnv1a(fmt::format("%d:%d", seed, i)));
		}

		return iv;
	}

	// RPCS3's AES-128 with the 0x0B key, as the block function the MOGG code in song_layer_formats.h takes
	struct mogg_aes
	{
		aes_context ctx{};

		mogg_aes()
		{
			aes_setkey_enc(&ctx, formats::mogg_0b_key.data(), 128);
		}

		void operator()(const u8* in, u8* out)
		{
			aes_crypt_ecb(&ctx, AES_ENCRYPT, in, out);
		}
	};

	bool open_package(fs::file& file, formats::stfs_reader& reader, const std::string& path)
	{
		if (!file.open(path))
		{
			return false;
		}

		return reader.open([&file](u64 offset, void* dst, usz size)
		{
			return file.read_at(offset, dst, size) == size;
		});
	}

	// Writes a file from a package to dst unless dst is already there, the same size and newer than the package
	// A song folder's album.png / album.jpg as the game's png_ps3 (256x256 DXT1, encoded by stb_dxt),
	// rebuilt when the picture is newer than it. False, writing nothing, if the picture cannot be read.
	bool write_album_art(const std::string& src, const std::string& dst)
	{
		fs::stat_t from{}, to{};

		if (!fs::get_stat(src, from) || from.size > 64 * 1024 * 1024)
		{
			song_layer_log.warning("Album art '%s' is missing or over 64 MB; the default cover is shown", src);
			return false;
		}

		if (fs::get_stat(dst, to) && to.size == 43720 && to.mtime >= from.mtime)
		{
			return true;
		}

		const fs::file file(src);
		const std::vector<u8> data = file ? file.to_vector<u8>() : std::vector<u8>{};
		int width = 0, height = 0, channels = 0;
		u8* rgb = data.empty() ? nullptr : stbi_load_from_memory(data.data(), ::narrow<int>(data.size()), &width, &height, &channels, 3);

		if (!rgb)
		{
			song_layer_log.warning("Could not decode album art '%s' (%s); the default cover is shown", src, data.empty() ? "unreadable" : stbi_failure_reason());
			return false;
		}

		const std::vector<u8> art = formats::make_png_ps3(rgb, static_cast<u32>(width), static_cast<u32>(height), [](const u8* pixels, u8* block)
		{
			stb_compress_dxt_block(block, pixels, 0, STB_DXT_HIGHQUAL);
		});

		stbi_image_free(rgb);

		if (art.empty() || !fs::write_file(dst, fs::rewrite, art))
		{
			song_layer_log.error("Could not write '%s' (%s)", dst, fs::g_tls_error);
			return false;
		}

		return true;
	}

	// A package's png_xbox album art as png_ps3, rewritten when the package is newer. False if the
	// package's file cannot be read or has a header no measured custom has.
	bool extract_art_if_stale(formats::stfs_reader& reader, const formats::stfs_entry& entry, const std::string& dst, s64 package_mtime)
	{
		if (fs::stat_t info{}; fs::get_stat(dst, info) && info.size == entry.size && info.mtime >= package_mtime)
		{
			return true;
		}

		std::vector<u8> data;

		if (!reader.read(entry, data))
		{
			song_layer_log.error("Could not read '%s' from a package (%s)", entry.path, reader.error());
			return false;
		}

		if (!formats::png_xbox_to_ps3(data))
		{
			song_layer_log.warning("'%s' is not an image layout seen in customs; the default cover is shown", entry.path);
			return false;
		}

		if (!fs::write_file(dst, fs::rewrite, data))
		{
			song_layer_log.error("Could not write '%s' (%s)", dst, fs::g_tls_error);
			return false;
		}

		return true;
	}

	bool extract_if_stale(formats::stfs_reader& reader, const formats::stfs_entry& entry, const std::string& dst, s64 package_mtime)
	{
		if (fs::stat_t info{}; fs::get_stat(dst, info) && info.size == entry.size && info.mtime >= package_mtime)
		{
			return true;
		}

		std::vector<u8> data;

		if (!reader.read(entry, data))
		{
			song_layer_log.error("Could not read '%s' from a package (%s)", entry.path, reader.error());
			return false;
		}

		if (!fs::write_file(dst, fs::rewrite, data))
		{
			song_layer_log.error("Could not write '%s' (%s)", dst, fs::g_tls_error);
			return false;
		}

		return true;
	}

	// Adds the songs of one Rock Band package (CON / LIVE, the format customs are downloaded in). Its
	// songs.dta entries go into the layer's songs.dta with three PS3 fixes; the MIDI and the lipsync
	// milo are copied into the cache now, the MOGG when it is first needed. Returns songs added.
	usz scan_package(const std::string& path, const std::string& rel, const std::string& songs_dir, bool keep_0a, std::unordered_map<std::string, layer_song>& songs, std::string& songs_dta)
	{
		fs::file file;
		formats::stfs_reader reader;

		if (!open_package(file, reader, path))
		{
			song_layer_log.error("Skipped package '%s': %s", rel, file ? reader.error() : std::string("cannot open"));
			return 0;
		}

		const s64 package_mtime = file.get_stat().mtime;
		const formats::stfs_entry* dta_file = reader.find("songs/songs.dta");
		std::vector<u8> dta_bytes;

		if (!dta_file || !reader.read(*dta_file, dta_bytes))
		{
			song_layer_log.error("Skipped package '%s': no readable songs/songs.dta", rel);
			return 0;
		}

		const std::string dta_text(dta_bytes.begin(), dta_bytes.end());
		const std::vector<std::string_view> entries = formats::split_dta(dta_text);

		if (entries.empty())
		{
			song_layer_log.error("Skipped package '%s': its songs.dta does not parse", rel);
			return 0;
		}

		usz added = 0;

		for (const std::string_view entry : entries)
		{
			const std::string folder = formats::dta_song_folder(entry);
			const std::string short_name = fmt::to_lower(folder);

			if (folder.empty() || folder.find_first_of("\\:") != umax || folder == "." || folder == "..")
			{
				song_layer_log.error("Skipped an entry of package '%s': no usable \"songs/<folder>/\" path", rel);
				continue;
			}

			if (songs.contains(short_name))
			{
				song_layer_log.error("Skipped '%s' in package '%s': another song already uses that folder name", folder, rel);
				continue;
			}

			const std::string base = "songs/" + folder + "/";
			const formats::stfs_entry* mogg = reader.find(base + folder + ".mogg");
			const formats::stfs_entry* midi = reader.find(base + folder + ".mid");
			const formats::stfs_entry* milo = reader.find(base + "gen/" + folder + ".milo_xbox");
			std::vector<u8> head;

			if (!mogg || !midi || !reader.read(*mogg, head, 8) || head.size() < 8)
			{
				song_layer_log.error("Skipped '%s' in package '%s': MOGG or MIDI missing", folder, rel);
				continue;
			}

			const u32 version = read_from_ptr<le_t<u32>>(head, 0);

			if (version != 0x0A && version != 0x0B)
			{
				// 0x0C and up are encrypted with other keys
				song_layer_log.warning("Skipped '%s' in package '%s': MOGG version 0x%02x is not supported yet (0x0A and 0x0B are)", folder, rel, version);
				continue;
			}

			const std::string dir = songs_dir + folder + "/";
			fs::create_path(dir + "gen");

			// RPCS3 serves the plain MIDI as the .mid.edat (see on_boot). The milo is the lipsync
			// data; the Xbox file is used as the PS3 one (unverified in the game)
			if (!extract_if_stale(reader, *midi, dir + folder + ".mid.edat", package_mtime) ||
				(milo && !extract_if_stale(reader, *milo, dir + "gen/" + folder + ".milo_ps3", package_mtime)))
			{
				continue;
			}

			// The album art: the Xbox file with every 16-bit word swapped is the PS3 one (relayed, Onyx)
			const std::string art_dst = dir + "gen/" + folder + "_keep.png_ps3";
			const formats::stfs_entry* art = reader.find(base + "gen/" + folder + "_keep.png_xbox");
			const bool has_art = art && extract_art_if_stale(reader, *art, art_dst, package_mtime);

			if (!has_art)
			{
				fs::remove_file(art_dst);
			}

			std::vector<std::string> fixes;

			// Numeric song ids only: the layer's own songs use numbers too (PS3 behaviour with text
			// ids is unverified)
			std::string fixed = formats::edit_dta_values(std::string(entry), "song_id", [&](std::string_view value) -> std::string
			{
				if (!value.empty() && std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; }))
				{
					return {};
				}

				const u32 id = 1'800'000'000 + fnv1a("package:" + short_name) % 100'000'000;
				fixes.push_back(fmt::format("song_id %s -> %d", value, id));
				return fmt::format("%d", id);
			});

			// Onyx: an Unrated (4) song is locked on PS3
			fixed = formats::edit_dta_values(std::move(fixed), "rating", [&](std::string_view value) -> std::string
			{
				if (value != "4")
				{
					return {};
				}

				fixes.push_back("rating 4 -> 2");
				return "2";
			});

			// Without usable art the game shows the default cover
			fixed = formats::edit_dta_values(std::move(fixed), "album_art", [&](std::string_view value) -> std::string
			{
				if (has_art || value == "FALSE" || value == "0")
				{
					return {};
				}

				fixes.push_back("album_art off");
				return "FALSE";
			});

			layer_song song;
			song.short_name = short_name;
			song.dir_name = folder;
			song.package_path = path;
			song.package_mogg = mogg->path;
			song.source_dir = path;
			song.mogg_0a = version == 0x0A && keep_0a;
			song.dta = fixed + "\n";
			song.sort_key = short_name;

			songs_dta += song.dta;
			song_layer_log.notice("Song '%s' <- package '%s' (MOGG 0x%02x%s%s)", folder, rel, version, fixes.empty() ? "" : "; ", fmt::merge(fixes, ", "));
			songs.emplace(short_name, std::move(song));
			added++;
		}

		return added;
	}

	// A package song's MOGG: copied out of the package, encrypted as 0x0B if it is 0x0A
	bool extract_package_mogg(const layer_song& song, const std::string& mogg_path)
	{
		fs::file file;
		formats::stfs_reader reader;
		const formats::stfs_entry* entry = nullptr;
		std::vector<u8> mogg;

		if (!open_package(file, reader, song.package_path) || !(entry = reader.find(song.package_mogg)) || !reader.read(*entry, mogg))
		{
			song_layer_log.error("Could not read '%s' from '%s' (%s)", song.package_mogg, song.package_path, reader.error());
			return false;
		}

		mogg_aes aes;
		mogg = formats::package_mogg_for_ps3(std::move(mogg), song.mogg_0a, make_mogg_iv(fnv1a(song.short_name)), aes);

		const std::string tmp_path = fmt::format("%s.%d.tmp", mogg_path, s_tmp_counter++);

		if (mogg.empty() || !fs::write_file(tmp_path, fs::rewrite, mogg) || !fs::rename(tmp_path, mogg_path, true))
		{
			song_layer_log.error("Could not write '%s' (%s)", mogg_path, mogg.empty() ? "malformed MOGG" : fmt::format("%s", fs::g_tls_error));
			fs::remove_file(tmp_path);
			return false;
		}

		song_layer_log.success("Extracted '%s' (%d bytes, version 0x%02x)", mogg_path, mogg.size(), read_from_ptr<le_t<u32>>(mogg, 0));
		return true;
	}

	// What holds a mix of several stems under full scale (see build_mogg); part of the recipe of every
	// MOGG with such a mix, so a change here rebuilds those MOGGs and no others
	constexpr std::string_view mix_limiter = "alimiter=limit=0.891:level=0:latency=1";

	// What a song folder's MOGG is made from. It is rebuilt when any of this changes (a stem added,
	// removed or newer, a channel count, the length, the MOGG version), not only when a stem gets newer.
	std::string mogg_recipe(const layer_song& song)
	{
		// "lead-in" is the silence before the audio (it was the lead-in before song.ini's delay was read,
		// and keeping the word keeps every existing recipe valid)
		std::string recipe = fmt::format("%s %s %d lead-in %d\n", cache_format, song.mogg_0a ? "0a" : "0b", song.length_ms, song.audio_delay_ms);

		for (const audio_input& in : song.inputs)
		{
			fs::stat_t stem{};

			if (!in.path.empty())
			{
				fs::get_stat(in.path, stem);
			}

			recipe += fmt::format("%s %d %d %d %s\n", in.owner, in.channels, stem.size, stem.mtime, in.path);

			for (const std::string& path : in.extra)
			{
				fs::stat_t extra{};
				fs::get_stat(path, extra);
				recipe += fmt::format("  + %d %d %s\n", extra.size, extra.mtime, path);
			}

			if (!in.extra.empty())
			{
				recipe += fmt::format("  %s\n", mix_limiter);
			}
		}

		return recipe;
	}

	bool build_mogg(const layer_song& song, const std::string& mogg_path, bool background)
	{
		if (!song.package_path.empty())
		{
			return extract_package_mogg(song, mogg_path);
		}

		const std::string tmp_base = fmt::format("%s.%d", mogg_path, s_tmp_counter++);
		const std::string ogg_path = tmp_base + ".tmp.ogg";
		const std::string log_path = tmp_base + ".ffmpeg.log";
		const double seconds = song.length_ms / 1000.;

		std::vector<std::string> args{s_state.ffmpeg, "-nostdin", "-v", "error", "-y"};
		std::string graph;
		std::string merge_inputs;

		usz file_index = 0; // ffmpeg's input number

		for (usz i = 0; i < song.inputs.size(); i++)
		{
			const audio_input& in = song.inputs[i];
			const std::string_view layout = in.channels == 1 ? "mono" : "stereo";

			if (in.path.empty())
			{
				args.insert(args.end(), {"-f", "lavfi", "-i", "anullsrc=r=44100:cl=mono"});
				graph += fmt::format("[%d:a]aresample=44100,aformat=sample_fmts=fltp:channel_layouts=%s", file_index++, layout);
			}
			else if (in.extra.empty())
			{
				args.insert(args.end(), {"-i", in.path});
				graph += fmt::format("[%d:a]aresample=44100,aformat=sample_fmts=fltp:channel_layouts=%s", file_index++, layout);
			}
			else
			{
				// Several stems summed at full level into this input's channels, then held under -1 dBFS.
				// Summed stems go over full scale (the library's two mixed kits peak at +2.4 and +5.5 dB,
				// 1,236 and 12,761 samples over after encoding), which a decoder to 16 bits clips. The
				// limiter acts on those peaks only, and latency=1 keeps its lookahead from delaying the
				// drums (that option needs ffmpeg 5 or newer)
				std::string mix;

				for (usz j = 0; j <= in.extra.size(); j++)
				{
					args.insert(args.end(), {"-i", j ? in.extra[j - 1] : in.path});
					graph += fmt::format("[%d:a]aresample=44100,aformat=sample_fmts=fltp:channel_layouts=%s[m%d_%d];", file_index++, layout, i, j);
					mix += fmt::format("[m%d_%d]", i, j);
				}

				graph += fmt::format("%samix=inputs=%d:duration=longest:normalize=0,aformat=sample_fmts=fltp:channel_layouts=%s,%s", mix, in.extra.size() + 1, layout, mix_limiter);
			}

			// The lead-in: the same silence before every channel as the MIDI has before its first note
			if (song.audio_delay_ms)
			{
				graph += fmt::format(",adelay=delays=%d:all=1", song.audio_delay_ms);
			}

			if (seconds > 0)
			{
				graph += fmt::format(",apad=whole_dur=%.3f", seconds);
			}

			graph += fmt::format("[a%d];", i);
			merge_inputs += fmt::format("[a%d]", i);
		}

		if (song.inputs.size() == 1)
		{
			graph += merge_inputs + "anull[out]";
		}
		else
		{
			graph += fmt::format("%samerge=inputs=%d[out]", merge_inputs, song.inputs.size());
		}

		args.insert(args.end(), {"-filter_complex", graph, "-map", "[out]"});

		if (seconds > 0)
		{
			args.insert(args.end(), {"-t", fmt::format("%.3f", seconds)});
		}

		// Small Ogg pages: Rock Band 3 decodes on the SPU, and ffmpeg's default (one page per second,
		// ~60 KB at 14 channels) crashed it on the first play (SPU "Unknown STOP code"). Customs that
		// play measure 3-12 KB per page; 20 ms pages measure 2.8 KB median, 8.5 KB max.
		args.insert(args.end(), {"-c:a", "libvorbis", "-q:a", "5", "-page_duration", "20000", "-f", "ogg", ogg_path});

		song_layer_log.notice("Encoding '%s' from %d input(s) in '%s'%s", mogg_path, song.inputs.size(), song.source_dir, background ? " (background)" : "");

		const int code = run_process(args, log_path, background);
		std::vector<u8> ogg;

		if (fs::file ogg_file(ogg_path); code == 0 && ogg_file)
		{
			ogg = ogg_file.to_vector<u8>();
		}

		fs::remove_file(ogg_path);

		if (ogg.empty())
		{
			const fs::file log_file(log_path);
			song_layer_log.error("ffmpeg failed (exit %d) for '%s': %s", code, song.source_dir, log_file ? log_file.to_string() : std::string("(no log)"));
			return false;
		}

		mogg_aes aes;
		std::string error;
		usz granules_fixed = 0;
		std::vector<u8> mogg = formats::wrap_mogg(std::move(ogg), !song.mogg_0a, make_mogg_iv(fnv1a(song.short_name)), aes, &error, &granules_fixed);

		if (mogg.empty())
		{
			song_layer_log.error("ffmpeg's output for '%s' is not usable Ogg Vorbis: %s", song.source_dir, error);
			return false;
		}

		if (granules_fixed)
		{
			song_layer_log.notice("Corrected the sample position on %d Ogg page(s) of '%s'", granules_fixed, mogg_path);
		}

		const std::string tmp_path = tmp_base + ".tmp";

		if (!fs::write_file(tmp_path, fs::rewrite, mogg) || !fs::rename(tmp_path, mogg_path, true))
		{
			song_layer_log.error("Could not write '%s' (%s)", mogg_path, fs::g_tls_error);
			fs::remove_file(tmp_path);
			return false;
		}

		fs::remove_file(log_path);
		fs::write_file(mogg_path + ".recipe", fs::rewrite, mogg_recipe(song));
		song_layer_log.success("Built '%s' (%d bytes, version 0x%02x)", mogg_path, mogg.size(), song.mogg_0a ? 0x0A : 0x0B);
		return true;
	}

	bool mogg_is_fresh(const layer_song& song, const std::string& mogg_path)
	{
		fs::stat_t mogg{};

		if (!fs::get_stat(mogg_path, mogg) || mogg.size == 0)
		{
			return false;
		}

		if (!song.package_path.empty())
		{
			fs::stat_t package{};
			return fs::get_stat(song.package_path, package) && package.mtime <= mogg.mtime;
		}

		// songs.dta is written from the same inputs, so a MOGG made from anything else would not match it
		const fs::file recipe(mogg_path + ".recipe");
		return recipe && recipe.to_string() == mogg_recipe(song);
	}

	// Builds a song's MOGG if it is missing or was made from other inputs. Returns its path, or
	// empty if the song is unknown or the build failed. built: set when this call encoded it.
	std::string ensure_mogg(const std::string& short_name, bool background, bool* built = nullptr)
	{
		layer_song song;
		std::string mogg_path;
		std::shared_ptr<std::mutex> build_lock;

		{
			std::lock_guard lock(s_state.mutex);
			const auto found = s_state.songs.find(short_name);

			if (found == s_state.songs.end())
			{
				return {};
			}

			song = found->second;
			mogg_path = s_state.pack_root + "songs/" + song.dir_name + "/" + song.dir_name + ".mogg";
			auto& slot = s_state.build_locks[short_name];

			if (!slot)
			{
				slot = std::make_shared<std::mutex>();
			}

			build_lock = slot;
		}

		// A second caller for the same song (the game, or another encoder) waits here for the first
		std::lock_guard lock(*build_lock);

		if (mogg_is_fresh(song, mogg_path))
		{
			return mogg_path;
		}

		if (!build_mogg(song, mogg_path, background))
		{
			return {};
		}

		if (built)
		{
			*built = true;
		}

		return mogg_path;
	}

	struct cached_mogg
	{
		std::string path;
		u64 size;
		s64 mtime; // last built or opened by the game (prepare touches it)
	};

	std::vector<cached_mogg> list_cached_moggs(const std::string& songs_dir)
	{
		std::vector<cached_mogg> result;

		for (auto&& entry : fs::dir(songs_dir))
		{
			if (!entry.is_directory || entry.name == "." || entry.name == "..")
			{
				continue;
			}

			const std::string path = songs_dir + entry.name + "/" + entry.name + ".mogg";

			if (fs::stat_t info{}; fs::get_stat(path, info) && !info.is_directory)
			{
				result.push_back({path, info.size, info.mtime});
			}
		}

		return result;
	}

	// Deletes the least recently opened MOGGs until the cache fits the budget. Never deletes keep.
	// A MOGG the game still has open fails to delete on Windows and is skipped.
	void enforce_budget(const std::string& songs_dir, u64 budget, const std::string& keep)
	{
		std::vector<cached_mogg> moggs = list_cached_moggs(songs_dir);
		u64 total = 0;

		for (const cached_mogg& m : moggs)
		{
			total += m.size;
		}

		if (total <= budget)
		{
			return;
		}

		std::sort(moggs.begin(), moggs.end(), [](const cached_mogg& a, const cached_mogg& b) { return a.mtime < b.mtime; });

		for (const cached_mogg& m : moggs)
		{
			if (total <= budget)
			{
				break;
			}

			if (m.path != keep && fs::remove_file(m.path))
			{
				fs::remove_file(m.path + ".recipe");
				total -= m.size;
				song_layer_log.notice("Evicted '%s' (%d MB) to keep the cache under %d MB", m.path, m.size >> 20, budget >> 20);
			}
		}
	}

	// Encodes MOGGs ahead of time, in library (title) order and below normal priority, so that
	// highlighting a song, which makes the game open its MOGG for the preview, rarely waits for an
	// encode. Stops when the cache reaches its budget, when the cache drive runs low, on the next
	// boot, or when emulation stops.
	void start_encoders(std::vector<std::string> order, u32 jobs)
	{
		const u64 generation = s_generation;
		const auto emu_id = Emu.GetEmulationIdentifier();
		const auto queue = std::make_shared<std::deque<std::string>>(order.begin(), order.end());
		const auto queue_mutex = std::make_shared<std::mutex>();
		const auto live = std::make_shared<std::atomic<u32>>(jobs);
		const auto encoded = std::make_shared<std::atomic<u32>>(0);

		song_layer_log.notice("Background encoding: %d song(s) to check, %d encoder(s)", order.size(), jobs);

		for (u32 i = 0; i < jobs; i++)
		{
			std::thread([=]()
			{
				thread_base::set_name(fmt::format("SongLayer Encoder %d", i));

				while (true)
				{
					std::string name;

					{
						std::lock_guard lock(*queue_mutex);

						if (!queue->empty())
						{
							name = std::move(queue->front());
							queue->pop_front();
						}
					}

					if (name.empty() || s_generation != generation || Emu.GetEmulationIdentifier() != emu_id)
					{
						break;
					}

					std::string songs_dir;
					u64 budget = 0;
					u64 floor = 0;

					{
						std::lock_guard lock(s_state.mutex);
						songs_dir = s_state.pack_root + "songs/";
						budget = s_state.cache_budget;
						floor = s_state.free_floor;
					}

					// The cache is only added up when it has a limit: that lists every song's folder, per song
					u64 cached = 0;

					if (budget)
					{
						for (const cached_mogg& m : list_cached_moggs(songs_dir))
						{
							cached += m.size;
						}
					}

					fs::device_stat device{};
					const bool low_disk = fs::statfs(songs_dir, device) && device.avail_free < floor;

					if ((budget && cached >= budget) || low_disk)
					{
						std::lock_guard lock(*queue_mutex);

						if (!queue->empty())
						{
							song_layer_log.warning("Background encoding stopped with %d song(s) left: %s, %d MB free on the cache drive (stops below %d MB)",
								queue->size() + 1, budget ? fmt::format("cache %d MB of %d MB", cached >> 20, budget >> 20) : std::string("no cache limit"), device.avail_free >> 20, floor >> 20);
							queue->clear();
						}

						break;
					}

					bool built = false;
					ensure_mogg(name, true, &built);
					*encoded += built ? 1 : 0;
				}

				if (--*live == 0)
				{
					song_layer_log.success("Background encoding ended: %d MOGG(s) encoded", encoded->load());
				}
			}).detach();
		}
	}

	u64 env_u64(const char* name, u64 fallback)
	{
		const std::string text = get_env_utf8(name);

		if (text.empty())
		{
			return fallback;
		}

		char* end = nullptr;
		const unsigned long long value = std::strtoull(text.c_str(), &end, 10);
		return end == text.c_str() ? fallback : value;
	}

	// One small virtual pack: USRDIR/<name> is the host folder packs_root/<name>/, which holds only
	// songs/songs.dta, and each song's cache folder is mounted at USRDIR/<name>/songs/<folder>
	struct layer_pack
	{
		std::string name;
		std::vector<std::pair<std::string, std::string>> folders; // folder name as mounted, the song's dir_name in the cache
	};

	// What prepare_pack found and wrote
	struct pack_scan
	{
		std::string source;             // the song folder
		std::string pack_root;          // the song cache (songs/<dir_name>/), with a trailing slash
		std::string packs_root;         // the small packs' own folders, with a trailing slash
		std::vector<layer_pack> packs;
		std::vector<std::string> order; // short names, in library (title) order
		usz package_songs = 0;
		usz packages = 0;
		usz skipped = 0;
		mogg_mode mode = mogg_mode::v0b;
		bool write_milo = true;
		u64 cache_budget = 0; // 0: no limit
	};
}

// Scans the song folder, writes the pack into the cache (songs.dta, the MIDIs, the milos and the album
// art; MOGGs are built later) and points the layer's state at it. False when there is no pack: another
// title, no song folder set, or an error (logged).
static bool prepare_pack(const std::string& title_id, pack_scan& scan)
{
	s_active = false;
	s_generation++;

	{
		std::lock_guard lock(s_state.mutex);
		s_state.songs.clear();
		s_state.build_locks.clear();
		s_state.pack_root.clear();
	}

	std::string source = get_env_utf8("RPCS3_SONG_LAYER_DIR");

	if (source.empty())
	{
		source = g_cfg.vfs.song_layer_dir.to_string();
	}

	if (source.empty() || std::find(supported_titles.begin(), supported_titles.end(), title_id) == supported_titles.end())
	{
		return false;
	}

	source = normalize_dir(source);

	if (!fs::is_dir(source))
	{
		song_layer_log.error("Song layer folder '%s' does not exist", source);
		return false;
	}

	std::string ffmpeg = get_env_utf8("RPCS3_SONG_LAYER_FFMPEG");

	if (ffmpeg.empty())
	{
		ffmpeg = g_cfg.vfs.song_layer_ffmpeg.to_string();
	}

	const std::string mode_text = fmt::to_lower(get_env_utf8("RPCS3_SONG_LAYER_MOGG"));
	const mogg_mode mode = mode_text == "0a" ? mogg_mode::v0a : mode_text == "both" ? mogg_mode::both : mogg_mode::v0b;

	// Every custom ships a lipsync milo; a song folder has none, so by default the layer writes one that
	// moves nothing. "none" leaves it out (to find out whether the game needs it).
	const bool write_milo = fmt::to_lower(get_env_utf8("RPCS3_SONG_LAYER_MILO")) != "none";

	const std::string pack_root = rpcs3::utils::get_cache_dir() + "songlayer/" + std::string(cache_format) + "/" + title_id + "/" + std::string(pack_dir_name) + "/";
	const std::string songs_dir = pack_root + "songs/";

	if (!fs::create_path(songs_dir))
	{
		song_layer_log.error("Could not create '%s' (%s)", songs_dir, fs::g_tls_error);
		return false;
	}

	std::vector<std::string> folders;
	std::vector<std::string> packages;
	std::vector<std::string> sngs;
	scan_folder(source, "", "", 0, folders, packages, sngs);

	// Free space the layer keeps on the cache drive (RPCS3_SONG_LAYER_FREE_MB): .sng unpacking and
	// background encoding both stop short of it
	const u64 free_floor = env_u64("RPCS3_SONG_LAYER_FREE_MB", 4096) << 20;

	// Song folders, and each .sng unpacked into the cache and read as one: the folder, and the path
	// that names the song
	std::vector<std::pair<std::string, std::string>> song_dirs;

	for (const std::string& rel : folders)
	{
		song_dirs.emplace_back(rel.empty() ? source : source + rel + '/', rel);
	}

	{
		const std::string sng_root = rpcs3::utils::get_cache_dir() + "songlayer/" + std::string(cache_format) + "/sng/";
		std::set<std::string> unpacked;

		for (const std::string& rel : sngs)
		{
			const std::string name = fmt::format("%08x", fnv1a(fmt::to_lower(rel)));

			// Two paths with one hash would share a folder
			if (unpacked.contains(name))
			{
				song_layer_log.error("Skipped '%s': its unpacking folder %s is taken by another .sng (rename one of them)", rel, name);
				continue;
			}

			if (unpack_sng(source + rel, sng_root + name + '/', free_floor))
			{
				song_dirs.emplace_back(sng_root + name + '/', rel);
				unpacked.insert(name);
			}
		}

		// An unpacking whose .sng has left the song folder goes too
		for (auto&& entry : fs::dir(sng_root))
		{
			if (entry.is_directory && entry.name != "." && entry.name != ".." && !unpacked.contains(entry.name))
			{
				fs::remove_all(sng_root + entry.name);
				song_layer_log.notice("Removed the unpacked copy '%s' (its .sng is no longer in the song folder)", entry.name);
			}
		}
	}

	std::string songs_dta;
	std::unordered_map<std::string, layer_song> songs;
	usz skipped = 0;

	for (const auto& [dir, rel] : song_dirs)
	{
		std::map<std::string, std::string> ini;
		std::set<std::string> parts;
		layer_song song = scan_song(dir, rel, ini, parts);

		if (song.short_name.empty())
		{
			skipped++;
			continue;
		}

		std::vector<layer_song> variants;

		if (mode == mogg_mode::both)
		{
			layer_song unencrypted = song;
			unencrypted.short_name += "a";
			unencrypted.mogg_0a = true;
			variants.push_back(std::move(song));
			variants.push_back(std::move(unencrypted));
		}
		else
		{
			song.mogg_0a = mode == mogg_mode::v0a;
			variants.push_back(std::move(song));
		}

		for (layer_song& variant : variants)
		{
			const std::string dir = songs_dir + variant.short_name + "/";
			const std::string midi = dir + variant.short_name + ".mid.edat";
			fs::create_path(dir + "gen");

			// RPCS3 serves an EDATA open of a file without the NPD header as plain data
			// (lv2_file::open_raw), and sceNpDrmIsAvailable accepts it as unencrypted, so the
			// chart is the user's notes.mid byte for byte, or the MIDI made for it (midi_data)
			if (!variant.midi_data.empty())
			{
				if (fs::file old(midi); !old || old.size() != variant.midi_data.size() || old.to_vector<u8>() != variant.midi_data)
				{
					if (!fs::write_file(midi, fs::rewrite, variant.midi_data))
					{
						song_layer_log.error("Could not write '%s' (%s)", midi, fs::g_tls_error);
						continue;
					}
				}
			}
			else
			{
				fs::stat_t src{}, dst{};

				if (!fs::get_stat(midi, dst) || !fs::get_stat(variant.midi_path, src) || src.size != dst.size || src.mtime > dst.mtime)
				{
					if (!fs::copy_file(variant.midi_path, midi, true))
					{
						song_layer_log.error("Could not copy '%s' (%s)", variant.midi_path, fs::g_tls_error);
						continue;
					}
				}
			}

			const std::string art_path = dir + "gen/" + variant.short_name + "_keep.png_ps3";
			variant.album_art = !variant.art_path.empty() && write_album_art(variant.art_path, art_path);

			if (!variant.album_art)
			{
				fs::remove_file(art_path);
			}

			const std::string milo_path = dir + "gen/" + variant.short_name + ".milo_ps3";

			if (write_milo)
			{
				// 30 frames per second of song (customs: 27.6-29.7, their lipsync ending at the last word)
				const std::vector<u8> milo = formats::make_empty_lipsync_milo(static_cast<u32>(std::max<u64>(variant.length_ms, 1000) * 30 / 1000));

				if (fs::file old(milo_path); !old || old.size() != milo.size() || old.to_vector<u8>() != milo)
				{
					if (!fs::write_file(milo_path, fs::rewrite, milo))
					{
						song_layer_log.error("Could not write '%s' (%s)", milo_path, fs::g_tls_error);
					}
				}
			}
			else
			{
				fs::remove_file(milo_path);
			}

			variant.dta = make_dta(variant, ini, parts, variant.mogg_0a && mode == mogg_mode::both);
			variant.sort_key = fmt::to_lower(formats::strip_rich_text(ini_str(ini, "name", rel))) + '/' + variant.short_name;
			variant.dir_name = variant.short_name;
			songs_dta += variant.dta;
			song_layer_log.notice("Song '%s' <- '%s'", variant.short_name, rel);
			songs.emplace(variant.short_name, std::move(variant));
		}
	}

	usz package_songs = 0;

	for (const std::string& rel : packages)
	{
		package_songs += scan_package(source + rel, rel, songs_dir, mode == mogg_mode::v0a, songs, songs_dta);
	}

	// The cache is no longer a pack itself (see the small packs below): a merged list left by an older build goes
	fs::remove_file(songs_dir + "songs.dta");

	// Cache folders of songs no longer in the song folder (everything under songs/ is the layer's own)
	for (auto&& entry : fs::dir(songs_dir))
	{
		if (entry.is_directory && entry.name != "." && entry.name != ".." && !songs.contains(fmt::to_lower(entry.name)))
		{
			fs::remove_all(songs_dir + entry.name);
			song_layer_log.notice("Removed the cache of '%s' (no longer in the song folder)", entry.name);
		}
	}

	// The MOGG cache limit (RPCS3_SONG_LAYER_CACHE_MB): none unless it is set, because a library built
	// ahead of time (build_all) is bigger than any default and would be evicted at the next boot. Without
	// a limit the layer still keeps RPCS3_SONG_LAYER_FREE_MB free on the cache drive.
	const u64 cache_budget = env_u64("RPCS3_SONG_LAYER_CACHE_MB", 0) << 20;

	std::vector<std::pair<std::string, std::string>> order; // sort key, short name

	for (const auto& [name, song] : songs)
	{
		order.emplace_back(song.sort_key, name);
	}

	std::sort(order.begin(), order.end());

	// Small packs. Highlighting a song in the song list makes the game read and parse its pack's whole
	// songs.dta on the main thread, every time, with no cache (a 3.6 h play log, 2026-12-17: about 1.8 ms
	// + 0.47 ms per KB, so a 160-song list holds the frame about 145 ms). So the songs are served in title
	// order as packs of RPCS3_SONG_LAYER_PACK_SONGS songs (default 10), each with only its own songs.dta;
	// the song files stay in the one cache folder and are mounted into their pack (on_boot), so a song
	// moving to another pack when the library changes rebuilds nothing. The game resolves the
	// highlight's songs/<song>/<song>/../../songs.dta lexically in the VFS, so it reaches the pack's list.
	const usz per_pack = static_cast<usz>(std::clamp<u64>(env_u64("RPCS3_SONG_LAYER_PACK_SONGS", 10), 1, 1000));
	const std::string packs_root = rpcs3::utils::get_cache_dir() + "songlayer/" + std::string(cache_format) + "/" + title_id + "/packs/";
	std::vector<layer_pack> packs;

	for (usz first = 0; first < order.size(); first += per_pack)
	{
		layer_pack pack;
		pack.name = fmt::format("%s%03d", pack_dir_name, packs.size() + 1);
		std::string pack_dta;

		for (usz i = first; i < std::min(order.size(), first + per_pack); i++)
		{
			const layer_song& song = songs.at(order[i].second);
			pack_dta += song.dta;

			// The folder as the entry spells it, and its case variants the game could also use: the entry's
			// key and lower case. VFS mount names match case exactly, where the host folders the layer
			// mounted before did not on Windows. Usually all three are one name.
			std::vector<std::string> names{song.dir_name};

			for (std::string other : {formats::dta_entry_key(song.dta), fmt::to_lower(song.dir_name)})
			{
				if (!other.empty() && fmt::to_lower(other) == fmt::to_lower(song.dir_name) && std::find(names.begin(), names.end(), other) == names.end())
				{
					names.push_back(std::move(other));
				}
			}

			for (std::string& name : names)
			{
				pack.folders.emplace_back(std::move(name), song.dir_name);
			}
		}

		const std::string dir = packs_root + pack.name + "/songs/";

		if (!fs::create_path(dir) || !fs::write_file(dir + "songs.dta", fs::rewrite, pack_dta))
		{
			song_layer_log.error("Could not write '%ssongs.dta' (%s)", dir, fs::g_tls_error);
			return false;
		}

		packs.push_back(std::move(pack));
	}

	// Packs of a bigger library before
	for (auto&& entry : fs::dir(packs_root))
	{
		if (entry.is_directory && entry.name != "." && entry.name != ".." &&
			std::none_of(packs.begin(), packs.end(), [&](const layer_pack& p) { return p.name == entry.name; }))
		{
			fs::remove_all(packs_root + entry.name);
		}
	}

	{
		std::lock_guard lock(s_state.mutex);
		s_state.pack_root = pack_root;
		s_state.ffmpeg = ffmpeg;
		s_state.songs = std::move(songs);
		s_state.cache_budget = cache_budget;
		s_state.free_floor = free_floor;
	}

	scan.source = source;
	scan.pack_root = pack_root;
	scan.packs_root = packs_root;
	scan.packs = std::move(packs);
	scan.package_songs = package_songs;
	scan.packages = packages.size();
	scan.skipped = skipped;
	scan.mode = mode;
	scan.write_milo = write_milo;
	scan.cache_budget = cache_budget;
	scan.order.clear();

	for (auto& entry : order)
	{
		scan.order.push_back(std::move(entry.second));
	}

	return true;
}

void song_layer::on_boot(const std::string& title_id)
{
	// The scan runs before the game starts, so its time is boot time: logged, for large libraries
	const auto scan_start = std::chrono::steady_clock::now();
	pack_scan scan;

	if (!prepare_pack(title_id, scan))
	{
		return;
	}

	if (scan.cache_budget)
	{
		enforce_budget(scan.pack_root + "songs/", scan.cache_budget, "");
	}

	const std::string usrdir = fmt::format("/dev_hdd0/game/%s/USRDIR/", title_id);

	for (usz i = 0; i < scan.packs.size(); i++)
	{
		const layer_pack& pack = scan.packs[i];
		bool ok = vfs::mount(usrdir + pack.name, scan.packs_root + pack.name + "/");

		for (const auto& [name, dir] : pack.folders)
		{
			ok = ok && vfs::mount(usrdir + pack.name + "/songs/" + name, scan.pack_root + "songs/" + dir + "/");
		}

		if (!ok)
		{
			song_layer_log.error("Could not mount %s%s; no layer songs this boot", usrdir, pack.name);

			for (usz j = 0; j <= i; j++)
			{
				vfs::unmount(usrdir + scan.packs[j].name);
			}

			return;
		}
	}

	s_active = true;

	song_layer_log.success("Mounted %d song(s) from '%s' as %d pack(s) at %s%s001.. in %d ms (%d from %d package(s); %d folder(s) skipped; MOGG %s; folder songs' lipsync %s; cache limit %s)", scan.order.size(),
		scan.source, scan.packs.size(), usrdir, pack_dir_name, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - scan_start).count(), scan.package_songs, scan.packages, scan.skipped,
		scan.mode == mogg_mode::v0a ? "0x0A" : scan.mode == mogg_mode::both ? "0x0B + 0x0A" : "0x0B", scan.write_milo ? "empty" : "none",
		scan.cache_budget ? fmt::format("%d MB", scan.cache_budget >> 20) : std::string("none"));

	// Background encoding (RPCS3_SONG_LAYER_JOBS, 0 turns it off)
	const u32 jobs = static_cast<u32>(std::min<u64>(env_u64("RPCS3_SONG_LAYER_JOBS", 2), 16));

	if (jobs > 0 && !scan.order.empty())
	{
		start_encoders(std::move(scan.order), jobs);
	}
}

int song_layer::build_all(const std::string& title_id)
{
	const auto start = std::chrono::steady_clock::now();
	const auto elapsed_s = [&]() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count() / 1000.; };

	const std::string log_dir = rpcs3::utils::get_cache_dir() + "songlayer/";
	fs::create_path(log_dir);
	fs::file progress(log_dir + "build.log", fs::rewrite);
	std::mutex say_mutex;

	// To the console that started RPCS3, if any, and to build.log (opened without a lock, so it can be read meanwhile)
	const auto say = [&](const std::string& line)
	{
		std::lock_guard lock(say_mutex);
		std::fputs((line + "\n").c_str(), stdout);
		std::fflush(stdout);

		if (progress)
		{
			progress.write(line + "\n");
		}
	};

	if (std::find(supported_titles.begin(), supported_titles.end(), title_id) == supported_titles.end())
	{
		say(fmt::format("'%s' is not a title the song layer serves (BLUS30463 or BLES00986)", title_id));
		return 2;
	}

	say(fmt::format("Scanning the song folder for %s", title_id));
	pack_scan scan;

	if (!prepare_pack(title_id, scan))
	{
		say("No pack: no song folder is set (\"Song layer folder\" in config.yml, or RPCS3_SONG_LAYER_DIR), it does not exist, or the cache could not be written (see RPCS3.log)");
		return 1;
	}

	const usz total = scan.order.size();
	const std::string songs_dir = scan.pack_root + "songs/";
	u64 floor = 0;

	{
		std::lock_guard lock(s_state.mutex);
		floor = s_state.free_floor;
	}

	const u32 threads = std::max(std::thread::hardware_concurrency(), 3u);
	const u32 jobs = static_cast<u32>(std::clamp<u64>(env_u64("RPCS3_SONG_LAYER_JOBS", threads - 2), 1, 16));

	say(fmt::format("Scanned %d song(s) from '%s' in %.1f s (%d folder(s) skipped); pack at '%s'", total, scan.source, elapsed_s(), scan.skipped, scan.pack_root));
	say(fmt::format("Building MOGGs with %d encoder(s); stops if the cache drive gets below %d MB free", jobs, floor >> 20));

	std::atomic<usz> next{0};
	std::atomic<usz> done{0};
	std::atomic<usz> built{0};
	std::atomic<usz> failed{0};
	std::atomic<bool> low_disk{false};
	std::vector<std::thread> workers;

	for (u32 i = 0; i < jobs; i++)
	{
		workers.emplace_back([&, i]()
		{
			thread_base::set_name(fmt::format("SongLayer Builder %d", i));

			while (!low_disk)
			{
				const usz index = next++;

				if (index >= total)
				{
					break;
				}

				if (fs::device_stat device{}; fs::statfs(songs_dir, device) && device.avail_free < floor)
				{
					if (!low_disk.exchange(true))
					{
						say(fmt::format("Stopping: %d MB free on the cache drive, under the %d MB the layer keeps free (RPCS3_SONG_LAYER_FREE_MB)", device.avail_free >> 20, floor >> 20));
					}

					break;
				}

				const std::string& name = scan.order[index];
				std::string source_dir;

				{
					std::lock_guard lock(s_state.mutex);

					if (const auto found = s_state.songs.find(name); found != s_state.songs.end())
					{
						source_dir = found->second.source_dir;
					}
				}

				bool was_built = false;
				const bool ok = !ensure_mogg(name, true, &was_built).empty();
				built += was_built ? 1 : 0;
				failed += ok ? 0 : 1;
				const usz count = ++done;

				say(fmt::format("[%d/%d] %s %s %s", count, total, !ok ? "FAILED" : was_built ? "built" : "ready", name, source_dir));
			}
		});
	}

	for (std::thread& worker : workers)
	{
		worker.join();
	}

	const usz left = total - done.load();
	const std::string summary = fmt::format("Done in %.1f min: %d of %d song(s) have a MOGG (%d built by this run), %d failed, %d not reached",
		elapsed_s() / 60, done.load() - failed.load(), total, built.load(), failed.load(), left);

	say(summary);
	song_layer_log.success("%s", summary);
	return failed || left ? 1 : 0;
}

void song_layer::prepare(const std::string& local_path)
{
	if (!s_active || !local_path.ends_with(".mogg"))
	{
		return;
	}

	std::string short_name;
	std::string songs_dir;
	u64 budget = 0;

	{
		std::lock_guard lock(s_state.mutex);

		if (!local_path.starts_with(s_state.pack_root))
		{
			return;
		}

		// <pack>/songs/<short>/<short>.mogg (short names are lower-case; the game's own case may differ)
		const std::string rel = fmt::to_lower(std::string_view(local_path).substr(s_state.pack_root.size()));
		const auto parts = fmt::split_sv(rel, {"/"});

		if (parts.size() != 3 || parts[0] != "songs" || parts[2] != std::string(parts[1]) + ".mogg" || !s_state.songs.contains(std::string(parts[1])))
		{
			return;
		}

		short_name = std::string(parts[1]);
		songs_dir = s_state.pack_root + "songs/";
		budget = s_state.cache_budget;
	}

	bool built = false;
	const std::string mogg_path = ensure_mogg(short_name, false, &built);

	if (mogg_path.empty())
	{
		return;
	}

	// Mark it as recently used, then make room for it if it was just built
	const s64 now = std::time(nullptr);
	fs::utime(mogg_path, now, now);

	if (built && budget)
	{
		enforce_budget(songs_dir, budget, mogg_path);
	}
}
