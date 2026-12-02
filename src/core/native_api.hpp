#pragma once

#include "core/types.hpp"

#include <filesystem>
#include <compare>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gdscript_lsp {

struct GodotVersion {
	uint32_t major = 0;
	uint32_t minor = 0;
	uint32_t patch = 0;
	auto operator<=>(const GodotVersion &) const = default;
	bool known() const { return major != 0; }
	std::string string() const;
};

enum class MemberAccess : uint8_t {
	Instance,
	Type,
};

struct NativeArgument {
	std::string name;
	std::string type = "Variant";
	bool has_default = false;
	std::string default_value;
	bool hard_type = true;

	NativeArgument() = default;
	NativeArgument(std::string p_name, std::string p_type, bool p_has_default = false,
			std::string p_default_value = {}) :
			name(std::move(p_name)), type(std::move(p_type)), has_default(p_has_default),
			default_value(std::move(p_default_value)) {}
};

struct CallableSignature {
	std::string return_type = "void";
	std::vector<NativeArgument> arguments;
	bool is_vararg = false;
	bool arity_known = true;
};

struct NativeMember {
	std::string owner;
	std::string name;
	std::string type;
	std::string detail;
	std::string documentation;
	SymbolKind kind = SymbolKind::Property;
	bool is_static = false;
	bool is_virtual = false;
	bool is_const = true;
	std::optional<bool> read_only;
	std::optional<CallableSignature> signature;
	std::unordered_set<std::string> enum_values;
};

bool is_type_level_member(const NativeMember &member);

struct NativeOperator {
	std::string name;
	std::string right_type; // Empty for unary operators; Variant is a wildcard.
	std::string return_type;
};

struct NativeClass {
	std::string name;
	std::string parent;
	bool builtin = false;
	std::optional<bool> instantiable;
	std::unordered_map<std::string, NativeMember> members;
	std::vector<std::string> member_order;
	std::vector<CallableSignature> constructors;
	bool operators_known = false;
	std::vector<NativeOperator> operators;
};

class NativeApi {
public:
	bool load(const std::filesystem::path &path, std::string *error = nullptr);
	bool has_class(std::string_view name) const;
	bool is_builtin_class(std::string_view name) const;
	const NativeClass *find_class(std::string_view name) const;
	const NativeMember *find_member(std::string_view class_name, std::string_view member) const;
	std::vector<const NativeMember *> members(std::string_view class_name,
		MemberAccess access = MemberAccess::Instance) const;
	const CallableSignature *find_utility_function(std::string_view name) const;
	const std::unordered_map<std::string, CallableSignature> &utility_functions() const { return utility_functions_; }
	const std::vector<CallableSignature> *constructors(std::string_view class_name) const;
	std::optional<std::string> singleton_type(std::string_view name) const;
	bool has_global_symbol(std::string_view name) const;
	bool is_global_enum(std::string_view name) const;
	std::optional<std::string> global_enum_for_value(std::string_view value) const;
	bool global_enum_has_value(std::string_view enum_name, std::string_view value) const;
	bool has_enum(std::string_view class_name, std::string_view enum_name) const;
	bool enum_has_value(std::string_view class_name, std::string_view enum_name, std::string_view value) const;
	std::vector<std::string> enum_values(std::string_view class_name, std::string_view enum_name) const;
	std::vector<std::string> global_enum_values(std::string_view enum_name) const;
	std::optional<int64_t> global_enum_value(std::string_view value) const;
	const std::unordered_map<std::string, NativeClass> &classes() const { return classes_; }
	std::string version() const { return version_; }
	GodotVersion version_info() const { return version_info_; }

private:
	std::unordered_map<std::string, NativeClass> classes_;
	std::unordered_map<std::string, CallableSignature> utility_functions_;
	std::unordered_map<std::string, std::string> singletons_;
	std::unordered_set<std::string> global_symbols_;
	std::unordered_map<std::string, std::unordered_set<std::string>> global_enums_;
	std::unordered_map<std::string, std::string> global_enum_values_;
	std::unordered_map<std::string, int64_t> global_enum_numeric_values_;
	std::string version_;
	GodotVersion version_info_;
};

// The Godot version the editor records in project.godot
// ([application] config/features=PackedStringArray("4.7", ...)), as major.minor.0.
std::optional<GodotVersion> project_feature_version(std::string_view project_settings);

// The version that version-dependent rules should follow: the project's version when it
// declares one (the API header when both share a major.minor, since it carries the patch),
// otherwise the loaded API's header.
GodotVersion target_godot_version(std::optional<GodotVersion> project, GodotVersion api_header);

struct NativeApiSelection {
	enum class Reason : uint8_t {
		None,       // nothing found
		Configured, // chosen by the caller (--api, GDSCRIPT_LSP_API)
		Override,   // res://.godot/addons/gdscript_parser/extension_api.json
		Exact,      // bundled file with the project's major.minor
		Older,      // closest older bundled minor: the project's minor is not bundled
		Newer,      // oldest bundled minor: the project is older than every bundled file
		Default,    // no usable project version: newest bundled file
	};
	std::filesystem::path path;
	std::optional<GodotVersion> project_version;
	GodotVersion api_version; // major.minor of a bundled file
	Reason reason = Reason::None;
};

// Picks native API metadata for a project: the project-generated override, otherwise the
// bundled godot-<major>.<minor>-extension-api.json matching the version by major.minor.
// The version is `version` when given (such as the running engine's), otherwise config/features.
// Bundled files are collected from <root>/addons/_lib/gdscript_lsp/data, <root>/data and
// extra_dirs; the first directory holding a given version wins.
NativeApiSelection select_native_api(const std::filesystem::path &project_root,
	const std::vector<std::filesystem::path> &extra_dirs = {},
	std::optional<GodotVersion> version = std::nullopt);
std::string describe(const NativeApiSelection &selection);

} // namespace gdscript_lsp
