#include "Folder.h"

#include "Bytes.h"
#include "Compression.h"
#include "Database.h"
#include "Pack.h"
#include "VaultLib.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>

namespace attrib
{

	namespace fs = std::filesystem;

	namespace
	{
		fs::path FromUtf8(const std::string& s)
		{
			return fs::path(std::u8string(s.begin(), s.end()));
		}
		std::string ToUtf8(const fs::path& p)
		{
			const std::u8string u = p.u8string();
			return std::string(u.begin(), u.end());
		}
		std::string Lower(std::string s)
		{
			for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
			return s;
		}
	} // namespace

	namespace
	{
		constexpr const char* kEventVaults = "gc.vaults";

		std::optional<std::string> FindDirNoCase(const std::string& dir, const std::string& name)
		{
			std::error_code ec;
			for (const auto& e : fs::directory_iterator(FromUtf8(dir), ec))
				if (e.is_directory(ec) && Lower(ToUtf8(e.path().filename())) == Lower(name)) return ToUtf8(e.path());
			return std::nullopt;
		}
	} // namespace

	std::optional<std::string> FindFileNoCase(const std::string& dir, const std::string& name)
	{
		std::error_code ec;
		for (const auto& e : fs::directory_iterator(FromUtf8(dir), ec))
			if (e.is_regular_file(ec) && Lower(ToUtf8(e.path().filename())) == Lower(name)) return ToUtf8(e.path());
		return std::nullopt;
	}

	namespace
	{
		struct PackProbe
		{
			bool pack = false;     // LooksLikePack
			bool database = false; // HoldsDatabase
			std::vector<std::string> vaults;
		};

		// The file read once: is it a pack, and with `describe`, its vaults and
		// does it hold a database?
		PackProbe Probe(const std::string& path, bool describe)
		{
			PackProbe out;
			auto read = [&](ByteSpan pack)
			{
				out.pack = true;
				if (!describe) return;
				PackSummary s = DescribePack(pack);
				out.database = s.hasDatabase;
				out.vaults = std::move(s.vaults);
			};
			try
			{
				const Bytes b = ReadFile(path);
				if (b.size() < 4) return out;
				if (IsPackData(b))
				{
					read(b);
					return out;
				}
				if (!ParseLzHeader(b)) return out;
				const Bytes u = Decompress(b);
				if (u.size() >= 4 && std::memcmp(u.data(), "VPAK", 4) == 0) read(u);
			}
			catch (const std::exception&)
			{
			}
			return out;
		}

		// The names the games load their packs by (GLOBAL\..., any case).
		bool GamePackName(const std::string& file)
		{
			static const char* const kNames[] = { "attributes.bin", "fe_attrib.bin", "cars_vault.bin", "gameplay.lzc", "gameplay.bin",
				"commerce.bin" };
			const std::string l = Lower(file);
			return std::any_of(std::begin(kNames), std::end(kNames), [&](const char* n) { return l == n; });
		}

		std::string FileName(const std::string& path)
		{
			return ToUtf8(FromUtf8(path).filename());
		}

		FolderFile Skipped(const std::string& path, std::string why)
		{
			FolderFile f;
			f.path = path;
			f.skipped = std::move(why);
			return f;
		}

		FolderFile Described(const std::string& path, const PackProbe& probe)
		{
			FolderFile f;
			f.path = path;
			f.vaults = probe.vaults;
			f.database = probe.database;
			return f;
		}
	} // namespace

	bool LooksLikePack(const std::string& path)
	{
		return Probe(path, false).pack;
	}

	bool HoldsDatabase(const std::string& path)
	{
		return Probe(path, true).database;
	}

	std::vector<std::vector<size_t>> CopyGroups(const std::vector<FolderFile>& files)
	{
		std::vector<std::vector<size_t>> out;
		for (size_t i = 0; i < files.size(); ++i)
		{
			const int g = files[i].copies;
			if (g < 0) continue;
			if (size_t(g) >= out.size()) out.resize(size_t(g) + 1);
			out[size_t(g)].push_back(i);
		}
		return out;
	}

	std::vector<std::string> SharedVaults(const std::vector<FolderFile>& files, const std::vector<size_t>& group)
	{
		std::vector<std::string> order, out;
		std::map<std::string, int> holders;
		for (size_t i : group)
		{
			std::set<std::string> own;
			for (const std::string& v : files[i].vaults)
				if (own.insert(Lower(v)).second)
				{
					if (!holders.count(Lower(v))) order.push_back(v);
					++holders[Lower(v)];
				}
		}
		for (const std::string& v : order)
			if (holders[Lower(v)] > 1) out.push_back(v);
		return out;
	}

	void ChooseCopy(std::vector<FolderFile>& files, size_t pick, bool all)
	{
		if (pick >= files.size() || files[pick].copies < 0) return;
		const std::vector<size_t> group = CopyGroups(files)[size_t(files[pick].copies)];
		// One database loads: the one picked, else (all of them) the first.
		size_t database = files[pick].database ? pick : files.size();
		if (all && database == files.size())
			for (size_t i : group)
				if (files[i].database)
				{
					database = i;
					break;
				}
		std::string shared;
		const std::vector<std::string> names = SharedVaults(files, group);
		for (size_t k = 0; k < names.size() && k < 3; ++k) shared += (k ? ", " : "") + names[k];
		if (names.size() > 3) shared += " and " + std::to_string(names.size() - 3) + " more";
		const std::string picked = FileName(files[pick].path);
		for (size_t i : group)
		{
			const bool load = i == pick || i == database || (all && !files[i].database);
			if (load) files[i].skipped.clear();
			else if (all) files[i].skipped = "is a database file of its own, and " + FileName(files[database].path) + " defines the classes";
			else files[i].skipped = "holds the same vaults as " + picked + " (" + shared + "), which loads in its place";
		}
		// The database file goes first, in place of the folder's attributes.bin
		// when it is one of the group: it defines the classes the others use.
		if (database < files.size() && database > 0 && files[0].copies == files[pick].copies)
			std::rotate(files.begin(), files.begin() + ptrdiff_t(database), files.begin() + ptrdiff_t(database) + 1);
	}

	std::vector<FolderFile> FolderPacks(const std::string& dir)
	{
		const std::optional<std::string> attrs = FindFileNoCase(dir, "attributes.bin");
		if (!attrs) throw std::runtime_error("no attributes.bin in " + dir);
		std::vector<FolderFile> out{ Described(*attrs, Probe(*attrs, true)) };
		out.front().database = true; // whatever it holds, it is the folder's database file
		out.front().gameFile = true;
		std::vector<fs::path> files;
		std::error_code ec;
		for (const auto& e : fs::directory_iterator(FromUtf8(dir), ec))
		{
			if (!e.is_regular_file(ec)) continue;
			const std::string ext = Lower(ToUtf8(e.path().extension()));
			if ((ext == ".bin" || ext == ".lzc") && ToUtf8(e.path()) != *attrs) files.push_back(e.path());
		}
		std::sort(files.begin(), files.end());
		for (const fs::path& f : files)
		{
			if (Lower(ToUtf8(f.extension())) == ".bin")
			{
				fs::path lzc = f;
				lzc.replace_extension(".lzc");
				if (FindFileNoCase(dir, ToUtf8(lzc.filename())))
				{
					out.push_back(Skipped(ToUtf8(f), ToUtf8(lzc.filename()) + " holds the same vaults"));
					continue;
				}
			}
			const PackProbe probe = Probe(ToUtf8(f), true);
			if (!probe.pack)
			{
				out.push_back(Skipped(ToUtf8(f), "not an attribute pack"));
				continue;
			}
			out.push_back(Described(ToUtf8(f), probe));
			out.back().gameFile = GamePackName(ToUtf8(f.filename()));
		}
		// World's event vaults, in GLOBAL\gc.vaults (the folders under it hold
		// other files, such as a mod's choices of gpcore.bin).
		if (const std::optional<std::string> gc = FindDirNoCase(dir, kEventVaults))
		{
			std::vector<fs::path> vaults;
			for (const auto& e : fs::directory_iterator(FromUtf8(*gc), ec))
				if (e.is_regular_file(ec) && Lower(ToUtf8(e.path().extension())) == ".bin") vaults.push_back(e.path());
			std::sort(vaults.begin(), vaults.end());
			const size_t first = out.size();
			for (const fs::path& f : vaults)
			{
				const PackProbe probe = Probe(ToUtf8(f), true);
				if (!probe.pack)
				{
					out.push_back(Skipped(ToUtf8(f), "not an attribute pack"));
					continue;
				}
				out.push_back(Described(ToUtf8(f), probe));
				const std::string stem = Lower(ToUtf8(f.stem()));
				out.back().gameFile = std::any_of(probe.vaults.begin(), probe.vaults.end(), [&](const std::string& v) { return Lower(v) == stem; });
			}
			// OGVI saves every event vault as a VPAK beside attributes.bin, where
			// the game doesn't look (VaultLib.h): that file is the newer.
			for (size_t i = 1; i < first; ++i)
			{
				FolderFile& root = out[i];
				if (!root.skipped.empty()) continue;
				const std::string stem = Lower(ToUtf8(FromUtf8(root.path).stem()));
				for (size_t j = first; j < out.size(); ++j)
				{
					FolderFile& event = out[j];
					if (!event.skipped.empty() || Lower(ToUtf8(FromUtf8(event.path).stem())) != stem || !vaultlib::MarkedPack(root.path)) continue;
					root.saveAs = event.path;
					event.skipped = "OGVI saved this event vault as " + ToUtf8(FromUtf8(root.path).filename()) +
						" beside attributes.bin, which loads in its place";
					break;
				}
			}
		}

		// Files holding a vault of the same name: the game loads one file of
		// each name, so one of them loads.
		std::vector<size_t> root(out.size());
		for (size_t i = 0; i < out.size(); ++i) root[i] = i;
		std::function<size_t(size_t)> find = [&](size_t i) { return root[i] == i ? i : root[i] = find(root[i]); };
		std::map<std::string, size_t> holder;
		for (size_t i = 0; i < out.size(); ++i)
		{
			if (!out[i].skipped.empty()) continue;
			for (const std::string& v : out[i].vaults)
			{
				const auto [it, added] = holder.emplace(Lower(v), i);
				if (!added) root[find(i)] = find(it->second);
			}
		}
		std::map<size_t, int> number;
		std::vector<size_t> size(out.size(), 0);
		for (size_t i = 0; i < out.size(); ++i)
			if (out[i].skipped.empty()) ++size[find(i)];
		for (size_t i = 0; i < out.size(); ++i)
		{
			if (!out[i].skipped.empty() || size[find(i)] < 2) continue;
			const auto [it, added] = number.emplace(find(i), int(number.size()));
			out[i].copies = it->second;
		}
		// The game's own file, else the first; attributes.bin in its group, and
		// outside it never another database file.
		for (const std::vector<size_t>& group : CopyGroups(out))
		{
			const bool withAttributes = group.front() == 0;
			auto fits = [&](size_t i, bool game) { return (!game || out[i].gameFile) && (withAttributes || !out[i].database); };
			size_t pick = withAttributes ? 0 : out.size();
			for (const bool game : {true, false})
				for (size_t i : group)
					if (pick == out.size() && fits(i, game)) pick = i;
			ChooseCopy(out, pick == out.size() ? group.front() : pick); // never moves attributes.bin from the front
		}
		// attributes.bin under another name (a translation, a backup) that holds
		// none of its vaults: a database of its own, which the folder's isn't.
		for (size_t i = 1; i < out.size(); ++i)
			if (out[i].database && out[i].skipped.empty())
				out[i].skipped = "a database file of its own, like attributes.bin (open it alone to edit it)";
		return out;
	}

	std::string FileModified(const std::string& path)
	{
		std::error_code ec;
		const fs::file_time_type written = fs::last_write_time(FromUtf8(path), ec);
		if (ec) return {};
		// file_time_type's clock to the system clock, the way every standard library takes.
		const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
			written - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
		const std::time_t when = std::chrono::system_clock::to_time_t(sys);
		std::tm t{};
#ifdef _WIN32
		localtime_s(&t, &when);
#else
		localtime_r(&when, &t);
#endif
		char buf[32];
		std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &t);
		return buf;
	}

	std::string FileSizeText(const std::string& path)
	{
		std::error_code ec;
		const uintmax_t n = fs::file_size(FromUtf8(path), ec);
		if (ec) return {};
		char buf[32];
		if (n >= 1024 * 1024) std::snprintf(buf, sizeof(buf), "%.1f MB", double(n) / (1024.0 * 1024.0));
		else if (n >= 1024) std::snprintf(buf, sizeof(buf), "%.1f KB", double(n) / 1024.0);
		else std::snprintf(buf, sizeof(buf), "%u bytes", unsigned(n));
		return buf;
	}

	std::string EventVaultPath(const std::string& pack, const std::string& file)
	{
		const fs::path dir = FromUtf8(pack).parent_path();
		if (Lower(ToUtf8(dir.filename())) == kEventVaults) return ToUtf8(dir / FromUtf8(file));
		const std::string d = ToUtf8(dir.empty() ? fs::path(".") : dir);
		const std::optional<std::string> gc = FindDirNoCase(d, kEventVaults);
		return ToUtf8((gc ? FromUtf8(*gc) : dir / kEventVaults) / FromUtf8(file));
	}

	std::optional<std::string> DatabaseFileFor(const std::string& pack)
	{
		const fs::path dir = FromUtf8(pack).parent_path();
		const std::string d = ToUtf8(dir.empty() ? fs::path(".") : dir);
		if (auto attrs = FindFileNoCase(d, "attributes.bin"))
		{
			// attributes.bin under another name defines its own classes.
			std::error_code ec;
			if (!fs::equivalent(FromUtf8(*attrs), FromUtf8(pack), ec) && HoldsDatabase(pack)) return pack;
			return attrs;
		}
		if (Lower(ToUtf8(dir.filename())) == kEventVaults && dir.has_parent_path())
			return FindFileNoCase(ToUtf8(dir.parent_path()), "attributes.bin");
		return std::nullopt;
	}

} // namespace attrib
