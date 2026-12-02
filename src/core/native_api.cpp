#include "core/native_api.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <map>
#include <sstream>
#include <unordered_set>

#include "core/text.hpp"

namespace gdscript_lsp {

std::string GodotVersion::string() const {
	return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
}

namespace {

using json = nlohmann::json;

std::string value_type(const json &value) {
	if (value.contains("type")) return value.value("type", "Variant");
	if (value.contains("return_type")) return value.value("return_type", "Variant");
	if (value.contains("return_value") && value["return_value"].is_object()) {
		return value["return_value"].value("type", "Variant");
	}
	return "void";
}

std::string method_detail(const std::string &owner, const json &method) {
	std::string result = "func " + owner + "." + method.value("name", "") + "(";
	bool first = true;
	for (const auto &argument : method.value("arguments", json::array())) {
		if (!first) result += ", ";
		first = false;
		result += argument.value("name", "arg") + ": " + argument.value("type", "Variant");
	}
	return result + ") -> " + value_type(method);
}

CallableSignature callable_signature(const json &value, bool arity_known = true) {
	CallableSignature result;
	result.return_type = value_type(value);
	result.is_vararg = value.value("is_vararg", false);
	result.arity_known = arity_known;
	for (const auto &argument : value.value("arguments", json::array())) {
		result.arguments.push_back({argument.value("name", "arg"), argument.value("type", "Variant"),
			argument.contains("default_value"), argument.value("default_value", "")});
	}
	return result;
}

void add_members(NativeClass &target, const json &source, const char *key, SymbolKind kind, bool arity_known) {
	if (!source.contains(key) || !source[key].is_array()) return;
	for (const auto &entry : source[key]) {
		NativeMember member;
		member.owner = target.name;
		member.name = entry.value("name", "");
		if (member.name.empty()) continue;
		member.type = value_type(entry);
		member.kind = kind;
		member.is_static = entry.value("is_static", false);
		member.is_virtual = entry.value("is_virtual", false);
		member.is_const = entry.value("is_const", true);
		if (kind == SymbolKind::Property && (entry.contains("getter") || entry.contains("setter")))
			member.read_only = entry.value("setter", "").empty();
		member.documentation = entry.value("description", "");
		std::vector<std::string> enum_value_order;
		if (kind == SymbolKind::Enum) {
			for (const auto &value : entry.value("values", json::array())) {
				auto name = value.value("name", "");
				if (!name.empty() && member.enum_values.insert(name).second) enum_value_order.push_back(std::move(name));
			}
		}
		if (kind == SymbolKind::Method) {
			member.detail = method_detail(target.name, entry);
			member.signature = callable_signature(entry, arity_known);
		}
		else if (kind == SymbolKind::Event) {
			// Signals are not callable, but their argument list is the payload
			// yielded by await. Reuse the signature storage for that metadata.
			member.signature = callable_signature(entry, arity_known);
			member.detail = member.name + ": Signal";
		}
		else member.detail = member.name + ": " + member.type;
		auto member_name = member.name;
		if (!target.members.contains(member_name)) target.member_order.push_back(member_name);
		target.members[member_name] = std::move(member);
		if (kind == SymbolKind::Enum) {
			for (const auto &value_name : enum_value_order) {
				NativeMember value;
				value.owner = target.name;
				value.name = value_name;
				value.type = "enum::" + target.name + "." + member_name;
				value.kind = SymbolKind::Constant;
				value.is_static = true;
				value.detail = value_name + ": " + value.type;
				if (target.members.try_emplace(value_name, std::move(value)).second) {
					target.member_order.push_back(value_name);
				}
			}
		}
	}
}

} // namespace

bool NativeApi::load(const std::filesystem::path &path, std::string *error) {
	classes_.clear();
	utility_functions_.clear();
	singletons_.clear();
	global_symbols_.clear();
	global_enums_.clear();
	global_enum_values_.clear();
	global_enum_numeric_values_.clear();
	version_.clear();
	version_info_ = {};
	std::ifstream stream(path);
	if (!stream) {
		if (error) *error = "cannot open " + path.string();
		return false;
	}
	json data = json::parse(stream, nullptr, false);
	if (data.is_discarded() || !data.is_object()) {
		if (error) *error = "invalid JSON in " + path.string();
		return false;
	}
	if (auto header = data.find("header"); header != data.end() && header->is_object()) {
		version_info_ = {header->value("version_major", 0u), header->value("version_minor", 0u),
			header->value("version_patch", 0u)};
		version_ = version_info_.string();
	}
	const bool arity_known = data.value("gdscript_lsp_schema", 0) >= 2 || data.contains("utility_functions");
	auto load_classes = [&](const char *key, bool builtin) {
		auto entries = data.find(key);
		if (entries == data.end() || !entries->is_array()) return;
		for (const auto &entry : *entries) {
			if (!entry.is_object()) continue;
			NativeClass value;
			value.name = entry.value("name", "");
			if (value.name.empty()) continue;
			value.parent = entry.value("inherits", builtin ? "" : "Object");
			value.builtin = builtin;
			if (entry.contains("is_instantiable")) value.instantiable = entry.value("is_instantiable", true);
			value.operators_known = builtin && entry.contains("operators") && entry["operators"].is_array();
			if (value.operators_known) for (const auto &op : entry["operators"]) {
				value.operators.push_back({op.value("name", ""), op.value("right_type", ""), op.value("return_type", "Variant")});
			}
			for (const auto &constructor : entry.value("constructors", json::array())) {
				value.constructors.push_back(callable_signature(constructor, arity_known));
			}
			add_members(value, entry, "methods", SymbolKind::Method, arity_known);
			add_members(value, entry, "constants", SymbolKind::Constant, arity_known);
			add_members(value, entry, "enums", SymbolKind::Enum, arity_known);
			add_members(value, entry, "members", SymbolKind::Property, arity_known);
			add_members(value, entry, "signals", SymbolKind::Event, arity_known);
			add_members(value, entry, "properties", SymbolKind::Property, arity_known);
			classes_[value.name] = std::move(value);
		}
	};
	load_classes("builtin_classes", true);
	load_classes("classes", false);
	// Object.free is supplied by GDScript, so it is absent from the extension API.
	if (auto object = classes_.find("Object"); object != classes_.end() && !object->second.members.contains("free")) {
		NativeMember member;
		member.owner = "Object";
		member.name = "free";
		member.kind = SymbolKind::Method;
		member.signature = CallableSignature{};
		member.detail = "func Object.free() -> void";
		object->second.members["free"] = std::move(member);
		object->second.member_order.push_back("free");
		NativeMember property;
		property.owner = "Object";
		property.name = "script";
		property.type = "Script";
		property.kind = SymbolKind::Property;
		object->second.members.try_emplace("script", std::move(property));
		if (version_info_ >= GodotVersion{4, 7, 0}) {
			NativeMember method;
			method.owner = "Object";
			method.name = "_get_property_list";
			method.kind = SymbolKind::Method;
			method.is_virtual = true;
			method.signature = CallableSignature{"Array[Dictionary]", {}, false};
			object->second.members.try_emplace(method.name, std::move(method));
		}
	}
	for (const auto &entry : data.value("utility_functions", json::array())) {
		auto name = entry.value("name", "");
		if (!name.empty()) {
			auto signature = callable_signature(entry, arity_known);
			// The API includes a representative argument for the vararg payload.
			// Only min/max have a required fixed prefix (two arguments).
			if (signature.is_vararg && name != "min" && name != "max")
				for (auto &argument : signature.arguments) argument.has_default = true;
			utility_functions_[name] = std::move(signature);
		}
	}
	for (const auto &entry : data.value("singletons", json::array())) {
		auto name = entry.value("name", "");
		if (!name.empty()) singletons_[name] = entry.value("type", name);
	}
	for (const auto &entry : data.value("global_constants", json::array())) {
		auto name = entry.value("name", "");
		if (!name.empty()) global_symbols_.insert(name);
	}
	for (const auto &enumeration : data.value("global_enums", json::array())) {
		auto name = enumeration.value("name", "");
		if (!name.empty()) {
			global_symbols_.insert(name);
			global_enums_[name] = {};
		}
		for (const auto &value : enumeration.value("values", json::array())) {
			auto value_name = value.value("name", "");
			if (!value_name.empty()) {
				global_symbols_.insert(value_name);
				bool unique_name = true;
				if (!name.empty()) {
					global_enums_[name].insert(value_name);
					auto [found, inserted] = global_enum_values_.emplace(value_name, name);
					if (!inserted && found->second != name) {
						found->second.clear();
						unique_name = false;
					}
				}
				if (unique_name && value.contains("value") && value["value"].is_number_integer()) {
					global_enum_numeric_values_[value_name] = value["value"].get<int64_t>();
				} else if (!unique_name) global_enum_numeric_values_.erase(value_name);
			}
		}
	}
	return true;
}

std::optional<int64_t> NativeApi::global_enum_value(std::string_view value) const {
	auto found = global_enum_numeric_values_.find(std::string(value));
	return found == global_enum_numeric_values_.end() ? std::nullopt : std::optional<int64_t>(found->second);
}

bool NativeApi::has_class(std::string_view name) const {
	return classes_.contains(std::string(name));
}

bool NativeApi::is_builtin_class(std::string_view name) const {
	auto *record = find_class(name);
	return record && record->builtin;
}

const NativeClass *NativeApi::find_class(std::string_view name) const {
	auto found = classes_.find(std::string(name));
	return found == classes_.end() ? nullptr : &found->second;
}

const NativeMember *NativeApi::find_member(std::string_view class_name, std::string_view member) const {
	std::unordered_set<std::string> visited;
	auto current = std::string(class_name);
	while (!current.empty() && visited.insert(current).second) {
		auto *record = find_class(current);
		if (!record) return nullptr;
		auto found = record->members.find(std::string(member));
		if (found != record->members.end()) return &found->second;
		current = record->parent;
	}
	return nullptr;
}

bool is_type_level_member(const NativeMember &member) {
	return member.is_static || member.kind == SymbolKind::Constant ||
		member.kind == SymbolKind::Enum || member.kind == SymbolKind::Class;
}

std::vector<const NativeMember *> NativeApi::members(std::string_view class_name, MemberAccess access) const {
	std::vector<const NativeMember *> result;
	std::unordered_set<std::string> member_names;
	std::unordered_set<std::string> visited;
	auto current = std::string(class_name);
	while (!current.empty() && visited.insert(current).second) {
		auto *record = find_class(current);
		if (!record) break;
		auto append = [&](bool type_level) {
			for (const auto &name : record->member_order) {
				auto found = record->members.find(name);
				if (found == record->members.end()) continue;
				const auto &member = found->second;
				auto is_type_level = is_type_level_member(member);
				if (is_type_level == type_level && member_names.insert(name).second) result.push_back(&member);
			}
		};
		if (access == MemberAccess::Instance) {
			append(false);
			append(true);
		} else {
			append(true);
		}
		current = record->parent;
	}
	return result;
}

const CallableSignature *NativeApi::find_utility_function(std::string_view name) const {
	auto found = utility_functions_.find(std::string(name));
	return found == utility_functions_.end() ? nullptr : &found->second;
}

const std::vector<CallableSignature> *NativeApi::constructors(std::string_view class_name) const {
	auto *record = find_class(class_name);
	return record ? &record->constructors : nullptr;
}

std::optional<std::string> NativeApi::singleton_type(std::string_view name) const {
	auto found = singletons_.find(std::string(name));
	if (found == singletons_.end()) return std::nullopt;
	return found->second;
}

bool NativeApi::has_global_symbol(std::string_view name) const {
	return global_symbols_.contains(std::string(name));
}

bool NativeApi::is_global_enum(std::string_view name) const {
	return global_enums_.contains(std::string(name));
}

std::optional<std::string> NativeApi::global_enum_for_value(std::string_view value) const {
	auto found = global_enum_values_.find(std::string(value));
	if (found == global_enum_values_.end() || found->second.empty()) return std::nullopt;
	return found->second;
}

bool NativeApi::global_enum_has_value(std::string_view enum_name, std::string_view value) const {
	auto found = global_enums_.find(std::string(enum_name));
	return found != global_enums_.end() && found->second.contains(std::string(value));
}

bool NativeApi::has_enum(std::string_view class_name, std::string_view enum_name) const {
	auto *member = find_member(class_name, enum_name);
	return member && member->kind == SymbolKind::Enum;
}

bool NativeApi::enum_has_value(std::string_view class_name, std::string_view enum_name, std::string_view value) const {
	auto *member = find_member(class_name, enum_name);
	return member && member->kind == SymbolKind::Enum && member->enum_values.contains(std::string(value));
}

std::vector<std::string> NativeApi::enum_values(std::string_view class_name, std::string_view enum_name) const {
	std::vector<std::string> result;
	auto *member = find_member(class_name, enum_name);
	if (member && member->kind == SymbolKind::Enum) result.assign(member->enum_values.begin(), member->enum_values.end());
	std::sort(result.begin(), result.end());
	return result;
}

std::vector<std::string> NativeApi::global_enum_values(std::string_view enum_name) const {
	std::vector<std::string> result;
	auto found = global_enums_.find(std::string(enum_name));
	if (found != global_enums_.end()) result.assign(found->second.begin(), found->second.end());
	std::sort(result.begin(), result.end());
	return result;
}

namespace {

// Parses "<major>.<minor>" with nothing else around it.
std::optional<std::pair<uint32_t, uint32_t>> parse_major_minor(std::string_view text) {
	auto dot = text.find('.');
	if (dot == std::string_view::npos || dot == 0 || dot + 1 == text.size()) return std::nullopt;
	uint32_t major = 0, minor = 0;
	auto first = text.substr(0, dot), second = text.substr(dot + 1);
	auto a = std::from_chars(first.data(), first.data() + first.size(), major);
	auto b = std::from_chars(second.data(), second.data() + second.size(), minor);
	if (a.ec != std::errc() || a.ptr != first.data() + first.size()) return std::nullopt;
	if (b.ec != std::errc() || b.ptr != second.data() + second.size()) return std::nullopt;
	return std::pair{major, minor};
}

std::string major_minor(GodotVersion version) {
	return std::to_string(version.major) + "." + std::to_string(version.minor);
}

std::string read_text(const std::filesystem::path &path) {
	std::ifstream stream(path, std::ios::binary);
	std::ostringstream buffer;
	buffer << stream.rdbuf();
	return buffer.str();
}

} // namespace

std::optional<GodotVersion> project_feature_version(std::string_view project_settings) {
	std::istringstream stream{std::string(project_settings)};
	std::string line, section;
	while (std::getline(stream, line)) {
		auto clean = trim(line);
		if (clean.size() >= 2 && clean.front() == '[' && clean.back() == ']') {
			section = trim(std::string_view(clean).substr(1, clean.size() - 2));
			continue;
		}
		if (section != "application") continue;
		auto separator = clean.find('=');
		if (separator == std::string::npos || trim(clean.substr(0, separator)) != "config/features") continue;
		// PackedStringArray("4.7", "Forward Plus"): the first "<major>.<minor>" string is the version.
		std::string_view value = clean;
		value.remove_prefix(separator + 1);
		for (size_t open = value.find('"'); open != std::string_view::npos; open = value.find('"', open)) {
			auto close = value.find('"', open + 1);
			if (close == std::string_view::npos) break;
			if (auto parsed = parse_major_minor(value.substr(open + 1, close - open - 1))) {
				return GodotVersion{parsed->first, parsed->second, 0};
			}
			open = close + 1;
		}
		return std::nullopt;
	}
	return std::nullopt;
}

GodotVersion target_godot_version(std::optional<GodotVersion> project, GodotVersion api_header) {
	if (!project) return api_header;
	if (api_header.known() && api_header.major == project->major && api_header.minor == project->minor) return api_header;
	return *project;
}

NativeApiSelection select_native_api(const std::filesystem::path &project_root,
		const std::vector<std::filesystem::path> &extra_dirs, std::optional<GodotVersion> version) {
	NativeApiSelection result;
	result.project_version = version ? version : project_feature_version(read_text(project_root / "project.godot"));

	std::error_code error;
	auto override_path = project_root / ".godot/addons/gdscript_parser/extension_api.json";
	if (std::filesystem::is_regular_file(override_path, error)) {
		result.path = override_path;
		result.reason = NativeApiSelection::Reason::Override;
		return result;
	}

	constexpr std::string_view prefix = "godot-", suffix = "-extension-api.json";
	std::vector<std::filesystem::path> directories = {
		project_root / "addons/_lib/gdscript_lsp/data", project_root / "data"};
	directories.insert(directories.end(), extra_dirs.begin(), extra_dirs.end());
	std::map<std::pair<uint32_t, uint32_t>, std::filesystem::path> bundled;
	for (const auto &directory : directories) {
		if (!std::filesystem::is_directory(directory, error)) continue;
		for (std::filesystem::directory_iterator entry(directory, error), end; !error && entry != end; entry.increment(error)) {
			auto name = entry->path().filename().string();
			if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) || !name.ends_with(suffix)) continue;
			auto version = parse_major_minor(std::string_view(name).substr(prefix.size(), name.size() - prefix.size() - suffix.size()));
			if (version && entry->is_regular_file(error)) bundled.try_emplace(*version, entry->path());
		}
		error.clear();
	}
	if (bundled.empty()) return result;

	auto choose = [&](auto found, NativeApiSelection::Reason reason) {
		result.path = found->second;
		result.api_version = {found->first.first, found->first.second, 0};
		result.reason = reason;
		return result;
	};
	if (result.project_version) {
		const auto &wanted = *result.project_version;
		if (auto exact = bundled.find({wanted.major, wanted.minor}); exact != bundled.end()) {
			return choose(exact, NativeApiSelection::Reason::Exact);
		}
		auto older = bundled.end(), newer = bundled.end();
		for (auto entry = bundled.begin(); entry != bundled.end(); ++entry) {
			if (entry->first.first != wanted.major) continue;
			if (entry->first.second < wanted.minor) older = entry;
			else if (newer == bundled.end()) newer = entry;
		}
		if (older != bundled.end()) return choose(older, NativeApiSelection::Reason::Older);
		if (newer != bundled.end()) return choose(newer, NativeApiSelection::Reason::Newer);
	}
	return choose(std::prev(bundled.end()), NativeApiSelection::Reason::Default);
}

std::string describe(const NativeApiSelection &selection) {
	using Reason = NativeApiSelection::Reason;
	std::string project = selection.project_version ? "Godot " + major_minor(*selection.project_version) + " project" : "";
	std::string bundled = "bundled Godot " + major_minor(selection.api_version) + " API";
	switch (selection.reason) {
		case Reason::None: return "no Godot API metadata found";
		case Reason::Configured: return "using configured API metadata " + selection.path.string();
		case Reason::Override: return "using project API metadata " + selection.path.string();
		case Reason::Exact: return project + ": using " + bundled;
		case Reason::Older:
		case Reason::Newer:
			return project + ": using " + bundled + " (" + major_minor(*selection.project_version) + " is not bundled)";
		case Reason::Default:
			if (!selection.project_version) return "no Godot version in project.godot: using " + bundled;
			return project + ": using " + bundled + " (Godot " + std::to_string(selection.project_version->major) +
				" is not supported)";
	}
	return {};
}

} // namespace gdscript_lsp
