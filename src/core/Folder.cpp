#include "Folder.h"

#include "Bytes.h"
#include "Compression.h"
#include "Database.h"
#include "Pack.h"
#include "VaultLib.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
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
		};

		// The file read once: is it a pack, and does it hold a database?
		PackProbe Probe(const std::string& path, bool database)
		{
			PackProbe out;
			try
			{
				const Bytes b = ReadFile(path);
				if (b.size() < 4) return out;
				if (IsPackData(b))
				{
					out.pack = true;
					if (database) out.database = DescribePack(b).hasDatabase;
					return out;
				}
				if (!ParseLzHeader(b)) return out;
				const Bytes u = Decompress(b);
				out.pack = u.size() >= 4 && std::memcmp(u.data(), "VPAK", 4) == 0;
				if (out.pack && database) out.database = DescribePack(u).hasDatabase;
			}
			catch (const std::exception&)
			{
			}
			return out;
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

	std::vector<FolderFile> FolderPacks(const std::string& dir)
	{
		const std::optional<std::string> attrs = FindFileNoCase(dir, "attributes.bin");
		if (!attrs) throw std::runtime_error("no attributes.bin in " + dir);
		std::vector<FolderFile> out{ {*attrs, {}, {}} };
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
					out.push_back({ ToUtf8(f), ToUtf8(lzc.filename()) + " holds the same vaults", {} });
					continue;
				}
			}
			const PackProbe probe = Probe(ToUtf8(f), true);
			if (!probe.pack)
			{
				out.push_back({ ToUtf8(f), "not an attribute pack", {} });
				continue;
			}
			// attributes.bin under another name (a translation, a backup): a
			// database of its own, which the folder's attributes.bin isn't.
			if (probe.database)
			{
				out.push_back({ ToUtf8(f), "a database file of its own, like attributes.bin (open it alone to edit it)", {} });
				continue;
			}
			out.push_back({ ToUtf8(f), {}, {} });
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
			for (const fs::path& f : vaults) out.push_back({ ToUtf8(f), LooksLikePack(ToUtf8(f)) ? std::string() : "not an attribute pack", {} });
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
		return out;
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
