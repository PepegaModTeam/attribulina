#pragma once

// The whole database as one file, for reading it outside the editor: as a
// mod script, or as JSON (doc/scripts.md, "Dumping a database").

#include "Database.h"
#include "Script.h"

#include <set>
#include <string>

namespace attrib::script
{

	struct DumpSettings
	{
		// Only these classes and their collections (empty: every class).
		std::set<uint32_t> classes;
	};

	// Every vault, class and collection of `db` as a mod script: a comment
	// naming the files, `create vault` for each vault but the database's, a
	// `class` statement for each class (with its static values), then each
	// class's collections as `collection` statements, parents first. Classes go
	// by name, and so do each collection's children, so two dumps line up in a
	// diff. Applied to the database it came from, it changes nothing.
	Script Dump(const Database& db, const DumpSettings& settings = {});

	// The same as JSON: the files with their vaults, the classes with their
	// fields, and the collections with their values, which read as a mod
	// script's do (doc/scripts.md has how each kind of value is written).
	std::string DumpJson(const Database& db, const DumpSettings& settings = {});

} // namespace attrib::script
