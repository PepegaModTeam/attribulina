#include "Dump.h"

#include "ClassDesign.h"
#include "Compression.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <stdexcept>

namespace attrib::script
{

	namespace
	{
		namespace fs = std::filesystem;
		using K = Statement::Kind;

		fs::path FromUtf8(const std::string& s)
		{
			return fs::path(std::u8string(s.begin(), s.end()));
		}
		std::string ToUtf8(const fs::path& p)
		{
			const std::u8string u = p.generic_u8string();
			return std::string(u.begin(), u.end());
		}
		std::string Lower(std::string s)
		{
			for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
			return s;
		}
		std::string Hex32(uint32_t v)
		{
			char b[16];
			std::snprintf(b, sizeof(b), "0x%08X", v);
			return b;
		}

		// Names in any case first, so "Default" and "default" sit together.
		bool NameLess(const std::string& a, const std::string& b)
		{
			const std::string la = Lower(a), lb = Lower(b);
			return la != lb ? la < lb : a < b;
		}

		// The folder of the database's own pack (attributes.bin), else of the first.
		fs::path DatabaseFolder(const Database& db)
		{
			for (const auto& pk : db.packs())
				for (const auto& v : pk->vaults)
					if (v->isDatabase) return FromUtf8(pk->path).parent_path();
			return db.packs().empty() ? fs::path() : FromUtf8(db.packs().front()->path).parent_path();
		}

		// A pack's file from the database's folder, with / (gc.vaults/x.bin).
		std::string FileOf(const LoadedPack& pk, const fs::path& folder)
		{
			const fs::path p = FromUtf8(pk.path);
			fs::path rel = folder.empty() ? p.filename() : p.lexically_relative(folder);
			if (rel.empty() || *rel.begin() == "..") rel = p.filename();
			return ToUtf8(rel);
		}

		struct Order
		{
			std::vector<const ClassDef*> classes;
			std::vector<const Collection*> collections; // parents first
		};

		Order OrderOf(const Database& db, const DumpSettings& st)
		{
			Order o;
			const KeyNames& names = db.names();
			auto byName = [&](auto* a, auto* b) { return NameLess(names.format(a->key), names.format(b->key)); };
			for (const auto& cls : db.classes())
				if (st.classes.empty() || st.classes.count(cls->key)) o.classes.push_back(cls.get());
			std::stable_sort(o.classes.begin(), o.classes.end(), byName);
			std::function<void(const Collection*)> walk = [&](const Collection* c)
			{
				o.collections.push_back(c);
				std::vector<const Collection*> kids(c->children.begin(), c->children.end());
				std::stable_sort(kids.begin(), kids.end(), byName);
				for (const Collection* k : kids) walk(k);
			};
			for (const ClassDef* cls : o.classes)
			{
				std::vector<const Collection*> roots;
				for (const Collection* c : cls->collections)
					if (!c->parent) roots.push_back(c);
				std::stable_sort(roots.begin(), roots.end(), byName);
				for (const Collection* r : roots) walk(r);
			}
			return o;
		}

		std::string VaultList(const LoadedPack& pk)
		{
			std::string names;
			const size_t shown = pk.vaults.size() <= 6 ? pk.vaults.size() : 3;
			for (size_t i = 0; i < shown; ++i) names += (i ? ", " : "") + pk.vaults[i]->name;
			if (shown == pk.vaults.size()) return names;
			return std::to_string(pk.vaults.size()) + " vaults (" + names + ", ...)";
		}

		// ------------------------------------------------------------ JSON ---

		// JSON text for `s`: UTF-8 as it is, a byte that doesn't make UTF-8 as
		// the Latin-1 character of that number.
		void JsonString(std::string& o, std::string_view s)
		{
			o += '"';
			for (size_t i = 0; i < s.size();)
			{
				const unsigned char c = static_cast<unsigned char>(s[i]);
				if (c < 0x80)
				{
					switch (c)
					{
						case '"': o += "\\\""; break;
						case '\\': o += "\\\\"; break;
						case '\n': o += "\\n"; break;
						case '\r': o += "\\r"; break;
						case '\t': o += "\\t"; break;
						default:
							if (c < 0x20)
							{
								char b[8];
								std::snprintf(b, sizeof(b), "\\u%04x", c);
								o += b;
							}
							else o += char(c);
					}
					++i;
					continue;
				}
				// A whole UTF-8 sequence goes as it is.
				const size_t n = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
				bool ok = n && i + n <= s.size() && c >= 0xC2 && c <= 0xF4;
				for (size_t k = 1; ok && k < n; ++k) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
				if (ok)
				{
					o.append(s.substr(i, n));
					i += n;
					continue;
				}
				char b[8];
				std::snprintf(b, sizeof(b), "\\u%04x", c);
				o += b;
				++i;
			}
			o += '"';
		}

		// Text JSON reads as a number (no hex, no nan or inf).
		bool JsonNumber(std::string_view t)
		{
			size_t i = 0;
			auto digits = [&]
			{
				const size_t b = i;
				while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) ++i;
				return i > b;
			};
			if (i < t.size() && t[i] == '-') ++i;
			if (i < t.size() && t[i] == '0') ++i;
			else if (!digits()) return false;
			if (i < t.size() && t[i] == '.')
			{
				++i;
				if (!digits()) return false;
			}
			if (i < t.size() && (t[i] == 'e' || t[i] == 'E'))
			{
				++i;
				if (i < t.size() && (t[i] == '+' || t[i] == '-')) ++i;
				if (!digits()) return false;
			}
			return i == t.size();
		}

		// A reference's `class/collection` (gameplay paths in segments) as one text.
		std::string Flat(const Value& v)
		{
			switch (v.kind)
			{
				case Value::Kind::Word: case Value::Kind::Number: case Value::Kind::String: return v.text;
				case Value::Kind::Binary:
					if (v.op == '/' && v.items.size() == 2) return Flat(*v.items[0]) + "/" + Flat(*v.items[1]);
					break;
				default: break;
			}
			return PrintValue(v);
		}

		bool Scalar(const Value& v)
		{
			switch (v.kind)
			{
				case Value::Kind::Tuple: case Value::Kind::List: case Value::Kind::Struct: return v.items.empty() && v.members.empty();
				default: return true;
			}
		}

		void Indent(std::string& o, int depth)
		{
			o += '\n';
			o.append(size_t(depth) * 2, ' ');
		}

		void JsonValue(std::string& o, const Value& v, int depth)
		{
			switch (v.kind)
			{
				case Value::Kind::Number:
					if (JsonNumber(v.text)) o += v.text;
					else JsonString(o, v.text);
					return;
				case Value::Kind::String: JsonString(o, v.text); return;
				case Value::Kind::Word:
					if (v.text == "true" || v.text == "false" || v.text == "null") o += v.text;
					else JsonString(o, v.text);
					return;
				case Value::Kind::Option: JsonString(o, "$" + v.text); return;
				case Value::Kind::Negate:
					if (!v.items.empty() && v.items[0]->kind == Value::Kind::Number && JsonNumber("-" + v.items[0]->text))
						o += "-" + v.items[0]->text;
					else JsonString(o, PrintValue(v));
					return;
				case Value::Kind::Binary: JsonString(o, Flat(v)); return;
				case Value::Kind::Bytes:
					o += "{\"bytes\": ";
					JsonString(o, v.text);
					o += '}';
					return;
				case Value::Kind::File:
					o += "{\"file\": ";
					JsonString(o, v.text);
					o += '}';
					return;
				case Value::Kind::Lua:
					o += "{\"lua\": ";
					JsonString(o, v.text);
					o += '}';
					return;
				case Value::Kind::Tuple:
				case Value::Kind::List:
				{
					// Numbers and names on one line; blocks one to a line.
					const bool flat = std::all_of(v.items.begin(), v.items.end(), [](const ValuePtr& x) { return Scalar(*x); });
					o += '[';
					for (size_t i = 0; i < v.items.size(); ++i)
					{
						if (i) o += flat ? ", " : ",";
						if (!flat) Indent(o, depth + 1);
						JsonValue(o, *v.items[i], depth + 1);
					}
					if (!flat && !v.items.empty()) Indent(o, depth);
					o += ']';
					return;
				}
				case Value::Kind::Struct:
				{
					o += '{';
					for (size_t i = 0; i < v.members.size(); ++i)
					{
						if (i) o += ',';
						Indent(o, depth + 1);
						JsonString(o, v.members[i].first);
						o += ": ";
						JsonValue(o, *v.members[i].second, depth + 1);
					}
					if (!v.members.empty()) Indent(o, depth);
					o += '}';
					return;
				}
			}
			JsonString(o, PrintValue(v));
		}

		// "key": then the value, on a line of its own at `depth`.
		void Member(std::string& o, bool& first, int depth, const std::string& key)
		{
			if (!first) o += ',';
			first = false;
			Indent(o, depth);
			JsonString(o, key);
			o += ": ";
		}

		void Text(std::string& o, bool& first, int depth, const std::string& key, const std::string& text)
		{
			Member(o, first, depth, key);
			JsonString(o, text);
		}

		void Raw(std::string& o, bool& first, int depth, const std::string& key, const std::string& raw)
		{
			Member(o, first, depth, key);
			o += raw;
		}

		// The values of a statement's body: each set by its path, comments as notes.
		void Values(std::string& o, bool& first, int depth, const std::string& key, const std::vector<Statement>& body)
		{
			std::vector<const Statement*> sets, notes;
			for (const Statement& s : body)
			{
				if (s.kind == K::Set && s.value) sets.push_back(&s);
				else if (s.kind == K::Comment) notes.push_back(&s);
			}
			Member(o, first, depth, key);
			o += '{';
			for (size_t i = 0; i < sets.size(); ++i)
			{
				if (i) o += ',';
				Indent(o, depth + 1);
				JsonString(o, sets[i]->path.steps.empty() ? sets[i]->path.field : sets[i]->path.text());
				o += ": ";
				JsonValue(o, *sets[i]->value, depth + 1);
			}
			if (!sets.empty()) Indent(o, depth);
			o += '}';
			if (notes.empty()) return;
			Member(o, first, depth, "notes");
			o += '[';
			for (size_t i = 0; i < notes.size(); ++i)
			{
				if (i) o += ", ";
				std::string t = notes[i]->comment;
				if (!t.empty() && t.front() == ' ') t.erase(0, 1);
				JsonString(o, t);
			}
			o += ']';
		}
	} // namespace

	Script Dump(const Database& db, const DumpSettings& settings)
	{
		const Order order = OrderOf(db, settings);
		const fs::path folder = DatabaseFolder(db);
		std::vector<Statement> out;
		auto comment = [&](const std::string& text)
		{
			Statement s;
			s.kind = K::Comment;
			s.comment = " " + text;
			out.push_back(std::move(s));
		};
		comment(std::string(settings.classes.empty() ? "Every vault, class and collection" : "Every vault, and the classes named with their collections,") +
			" of " + (folder.empty() ? std::string("the database") : ToUtf8(folder.filename())) + ", as Attribulina read them.");
		comment("Applied to that database, it changes nothing. Its files:");
		for (const auto& pk : db.packs())
			comment("  " + FileOf(*pk, folder) + (pk->compression ? std::string(" (") + LzKindName(*pk->compression) + ")" : std::string()) + ": " +
				VaultList(*pk));
		for (const auto& pk : db.packs())
			for (const auto& v : pk->vaults)
				if (!v->isDatabase) out.push_back(CreateVaultStatement(*v));
		for (const ClassDef* cls : order.classes) out.push_back(ClassStatement(db, *cls));
		for (Statement& s : Export(db, order.collections)) out.push_back(std::move(s));
		return NewScript(db, std::move(out));
	}

	std::string DumpJson(const Database& db, const DumpSettings& settings)
	{
		const Order order = OrderOf(db, settings);
		const fs::path folder = DatabaseFolder(db);
		const KeyNames& names = db.names();
		std::string o = "{";
		bool first = true;
		Text(o, first, 1, "format", "attribulina dump");
		Raw(o, first, 1, "version", "1");
		Text(o, first, 1, "game", GameId(db));
		Text(o, first, 1, "folder", folder.empty() ? std::string() : ToUtf8(folder.filename()));

		Member(o, first, 1, "files");
		o += '[';
		for (size_t i = 0; i < db.packs().size(); ++i)
		{
			const LoadedPack& pk = *db.packs()[i];
			o += i ? "," : "";
			Indent(o, 2);
			o += "{\"file\": ";
			JsonString(o, FileOf(pk, folder));
			o += ", \"compression\": ";
			if (pk.compression) JsonString(o, LzKindName(*pk.compression));
			else o += "null";
			o += ", \"vaults\": [";
			for (size_t k = 0; k < pk.vaults.size(); ++k)
			{
				o += k ? ", " : "";
				JsonString(o, pk.vaults[k]->name);
			}
			o += "]}";
		}
		if (!db.packs().empty()) Indent(o, 1);
		o += ']';

		Member(o, first, 1, "classes");
		o += '[';
		for (size_t i = 0; i < order.classes.size(); ++i)
		{
			const ClassDef& cls = *order.classes[i];
			const ClassDesign d = DesignOf(db, cls);
			const Statement st = ClassStatement(db, cls);
			o += i ? "," : "";
			Indent(o, 2);
			o += '{';
			bool f = true;
			Text(o, f, 3, "name", names.format(cls.key));
			Text(o, f, 3, "key", Hex32(cls.key));
			Text(o, f, 3, "vault", cls.vault ? cls.vault->name : std::string());
			Raw(o, f, 3, "collections", std::to_string(cls.collections.size()));
			if (!st.settings.empty())
			{
				Member(o, f, 3, "settings");
				o += '{';
				for (size_t k = 0; k < st.settings.size(); ++k)
				{
					o += k ? ", " : "";
					JsonString(o, st.settings[k].first);
					o += ": " + std::to_string(st.settings[k].second);
				}
				o += '}';
			}
			Member(o, f, 3, "fields");
			o += '[';
			std::vector<std::pair<std::string, const Statement*>> statics;
			for (size_t k = 0; k < d.fields.size(); ++k)
			{
				const FieldDesign& fd = d.fields[k];
				const FieldDef* def = cls.field(fd.key);
				const TypeInfo* t = db.typeByHash(fd.typeHash);
				const std::string name = names.format(fd.key);
				o += k ? "," : "";
				Indent(o, 4);
				o += "{\"name\": ";
				JsonString(o, name);
				o += ", \"key\": ";
				JsonString(o, Hex32(fd.key));
				o += ", \"storage\": ";
				JsonString(o, FieldStorageName(fd.storage));
				o += ", \"type\": ";
				JsonString(o, t ? t->name : Hex32(fd.typeHash));
				if (fd.array) o += ", \"count\": " + std::to_string(fd.count);
				if (def && fd.storage != FieldStorage::Entry) o += ", \"offset\": " + std::to_string(def->offset);
				if (def) o += ", \"size\": " + std::to_string(def->size);
				if (!fd.searchable) o += ", \"searchable\": false";
				o += '}';
				if (k < st.body.size() && st.body[k].kind == K::ClassField && st.body[k].value) statics.push_back({ name, &st.body[k] });
			}
			if (!d.fields.empty()) Indent(o, 3);
			o += ']';
			if (!statics.empty())
			{
				Member(o, f, 3, "static");
				o += '{';
				for (size_t k = 0; k < statics.size(); ++k)
				{
					o += k ? "," : "";
					Indent(o, 4);
					JsonString(o, statics[k].first);
					o += ": ";
					JsonValue(o, *statics[k].second->value, 4);
				}
				Indent(o, 3);
				o += '}';
			}
			// Static bytes no static field covers (World's gameplay).
			for (const Statement& b : st.body)
				if (b.kind == K::ClassField && b.word == "bytes" && b.value) Text(o, f, 3, "static_bytes", b.value->text);
			Indent(o, 2);
			o += '}';
		}
		if (!order.classes.empty()) Indent(o, 1);
		o += ']';

		Member(o, first, 1, "collections");
		o += '[';
		const std::vector<Statement> made = Export(db, order.collections);
		if (made.size() != order.collections.size()) throw std::logic_error("DumpJson: a collection without its statement");
		for (size_t i = 0; i < order.collections.size(); ++i)
		{
			const Collection& c = *order.collections[i];
			o += i ? "," : "";
			Indent(o, 2);
			o += '{';
			bool f = true;
			Text(o, f, 3, "class", names.format(c.classKey));
			Text(o, f, 3, "name", names.format(c.key));
			Text(o, f, 3, "key", Hex32(c.key));
			if (c.parent || c.parentKey) Text(o, f, 3, "parent", names.format(c.parent ? c.parent->key : c.parentKey));
			else Raw(o, f, 3, "parent", "null");
			Text(o, f, 3, "vault", c.vault ? c.vault->name : std::string());
			Values(o, f, 3, "values", made[i].body);
			Indent(o, 2);
			o += '}';
		}
		if (!order.collections.empty()) Indent(o, 1);
		o += "]\n}\n";
		return o;
	}

} // namespace attrib::script
