#pragma once

// Which files of a game folder hold its database, in the order they load.
// The editor's File > Open Folder and attribcli both use it.

#include <optional>
#include <string>
#include <vector>

namespace attrib
{

	struct FolderFile
	{
		std::string path;
		std::string skipped; // why it isn't loaded; empty: load it
		// Where it is saved once loaded, as one of World's event vault files:
		// OGVI's VPAK save of an event vault, in the folder above gc.vaults
		// (vaultlib::MoveToEventVaultFile). Empty: where it is.
		std::string saveAs;
		std::vector<std::string> vaults; // a pack's vault names
		bool database = false;           // it holds a DatabaseLoadData, as attributes.bin does
		// A name the game loads: attributes.bin, FE_ATTRIB.BIN, cars_vault.bin,
		// gameplay.lzc or .bin, commerce.bin, or an event vault file in
		// gc.vaults named after its vault.
		bool gameFile = false;
		// Files holding the same vaults as another file of the folder (a copy,
		// a backup, a translation under another name) share a number here, from
		// 0: the game loads one file of each name, so only one of them loads
		// (CopyGroups). -1: no other file holds its vaults.
		int copies = -1;
	};

	// attributes.bin first (it defines the classes), then the other packs by
	// name. A .bin is skipped when its .lzc twin is there (the .lzc is the file
	// the game loads; the .bin holds the same vaults), and so is any .bin or
	// .lzc that isn't an attribute pack (GLOBALB.LZC is a compressed bundle)
	// or holds a database of its own (attributes.bin under another name, such
	// as "attributes - russian.bin").
	// World's event vaults follow, from the gc.vaults folder inside it (only
	// the files directly in it). A pack VaultLib wrote beside attributes.bin
	// that has the name of one of them is OGVI's save of that event vault: it
	// loads, with saveAs, and the gc.vaults copy is skipped.
	// Packs that hold a vault of the same name (a copy of FE_ATTRIB.BIN, or of
	// attributes.bin, beside it) are a group (FolderFile::copies): one of them
	// loads, the game's own file when there is one (else the first by name),
	// and the others are skipped, saying which file loads in their place.
	// ChooseCopy loads another. A file holding a database outside
	// attributes.bin's group is skipped too. Throws when the folder has no
	// attributes.bin.
	std::vector<FolderFile> FolderPacks(const std::string& dir);

	// The groups of files holding the same vaults, by FolderFile::copies: each
	// group's indices into `files`, in the folder's order.
	std::vector<std::vector<size_t>> CopyGroups(const std::vector<FolderFile>& files);
	// The vault names the files of a group share, in the first file's order.
	std::vector<std::string> SharedVaults(const std::vector<FolderFile>& files, const std::vector<size_t>& group);
	// Loads `pick` (an index into `files`) of its group and skips the others,
	// or with `all`, every file of `pick`'s group: merged, as one database,
	// the later files' collections over the earlier's (no file holding a
	// database joins another; the game never loads them so). A database file
	// picked goes first, since it defines the classes.
	void ChooseCopy(std::vector<FolderFile>& files, size_t pick, bool all = false);

	// The attributes.bin that defines the classes of the pack at `pack`: the one
	// beside it, or for one of World's event vaults (gc.vaults\x.bin), the one
	// in the folder above. A pack that holds a database itself (attributes.bin
	// under another name) is its own: `pack` comes back.
	std::optional<std::string> DatabaseFileFor(const std::string& pack);

	// Where World's event vault file `file` ("x.bin") goes for the database
	// whose attributes.bin, or one of whose event vaults, is at `pack`: in the
	// gc.vaults folder beside attributes.bin (as it is spelled there, when it
	// is), or beside the event vault.
	std::string EventVaultPath(const std::string& pack, const std::string& file);

	// A VPAK, a compressed one, or one of World's event vaults.
	bool LooksLikePack(const std::string& path);

	// The pack at `path` holds a DatabaseLoadData (the type table and classes,
	// as attributes.bin does). False for a file that isn't a pack.
	bool HoldsDatabase(const std::string& path);

	// When the file at `path` was last written, in local time
	// ("2026-12-05 14:03"), and its size ("12.3 MB"): for telling copies apart.
	// Empty when it can't be read.
	std::string FileModified(const std::string& path);
	std::string FileSizeText(const std::string& path);

	// `name` in `dir`, matched case-insensitively.
	std::optional<std::string> FindFileNoCase(const std::string& dir, const std::string& name);

} // namespace attrib
