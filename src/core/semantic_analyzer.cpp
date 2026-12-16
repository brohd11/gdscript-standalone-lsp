#include "core/semantic_analyzer.hpp"
#include "core/syntax_checks.hpp"
#include "core/warnings.hpp"

#include "core/document.hpp"
#include "core/gdscript_api.hpp"
#include "core/text.hpp"
#include "core/syntax_walk.hpp"
#include "core/workspace.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <limits>
#include <optional>
#include <sstream>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace gdscript_lsp {
namespace {

const SyntaxNode *field(const SyntaxNode &node, std::string_view name) {
	for (const auto &child : node.children) if (child.field == name) return &child;
	return nullptr;
}

const SyntaxNode *child_kind(const SyntaxNode &node, std::string_view kind) {
	for (const auto &child : node.children) if (child.kind == kind) return &child;
	return nullptr;
}

std::string text(const Document &document, const SyntaxNode &node) {
	return trim(document.text(node));
}

const SyntaxNode *first_identifier(const SyntaxNode &node) {
	const SyntaxNode *result = nullptr;
	walk_syntax(node, [&](const SyntaxNode &part) {
		if (result) return false;
		if (part.kind == "identifier" || part.kind == "name") { result = &part; return false; }
		return true;
	});
	return result;
}

struct Binding {
	std::string name;
	std::string warning;
	Range range;
	bool read = false;
	bool written = false;
	bool assigned = true;
	bool default_initialized = false;
	size_t function_depth = 0;
};

enum class ConstantState {
	Unknown,
	Constant,
	Runtime,
};

using ReducedValue = std::variant<std::monostate, bool, int64_t, double, std::string>;

struct Value {
	ResolvedType type;
	std::shared_ptr<Binding> binding;
	std::vector<Value> elements;
	bool array_literal = false;
	bool dictionary_literal = false;
	bool enum_namespace = false;
	std::vector<CallableSignature> signatures;
	bool resolved = false;
	bool callable = false;
	ConstantState constant = ConstantState::Unknown;
	ReducedValue reduced;
	bool suppress_invalid_constant = false;
	bool immutable = false;
	bool hard_type = true;
	bool coroutine = false;
	bool explicit_return_type = false;
	const Symbol *untyped_script_callable = nullptr;
	bool superclass_receiver = false;
	bool native_property_copy = false;
	bool temporary_native_property = false;
	// Script signature type names are relative to the class that declares the
	// callable, not the class containing the call site.
	std::string callable_context_id;
	Value() = default;
	Value(ResolvedType p_type, std::vector<CallableSignature> p_signatures,
			bool p_resolved, bool p_callable, std::string p_callable_context_id = {}) :
			type(std::move(p_type)), signatures(std::move(p_signatures)), resolved(p_resolved),
			callable(p_callable), constant(p_resolved ? ConstantState::Runtime : ConstantState::Unknown),
			callable_context_id(std::move(p_callable_context_id)) {}
};

using Scope = std::unordered_map<std::string, Value>;

enum class MemberAccessKind {
	Property,
	Method,
};

bool inferred_annotation(std::string_view value) {
	std::string compact;
	for (char character : value) if (!std::isspace(static_cast<unsigned char>(character))) compact += character;
	return compact == ":=";
}

std::string normalized_color_name(std::string_view name) {
	std::string result;
	for (unsigned char character : name) {
		if (std::string_view(" -_'.").find(character) == std::string_view::npos)
			result += static_cast<char>(std::toupper(character));
	}
	return result;
}

bool is_html_color(std::string_view code) {
	if (code.starts_with('#')) code.remove_prefix(1);
	const auto length = code.size();
	return (length == 3 || length == 4 || length == 6 || length == 8) &&
			std::all_of(code.begin(), code.end(), [](unsigned char character) { return std::isxdigit(character); });
}

bool nullable_return_type(const ResolvedType &type) {
	return type.kind == TypeKind::Variant || type.kind == TypeKind::NativeClass || type.kind == TypeKind::ScriptClass;
}

std::optional<std::string> string_literal_value(std::string value) {
	value = trim(value);
	if (value.starts_with('&') || value.starts_with('^')) value.erase(value.begin());
	if (value.size() < 2 || (value.front() != '"' && value.front() != '\'') || value.back() != value.front()) {
		return std::nullopt;
	}
	return value.substr(1, value.size() - 2);
}

std::optional<int64_t> integer_literal_value(std::string value) {
	value.erase(std::remove(value.begin(), value.end(), '_'), value.end());
	int base = 10;
	size_t offset = 0;
	if (value.starts_with("0x") || value.starts_with("0X")) { base = 16; offset = 2; }
	else if (value.starts_with("0o") || value.starts_with("0O")) { base = 8; offset = 2; }
	else if (value.starts_with("0b") || value.starts_with("0B")) { base = 2; offset = 2; }
	int64_t result = 0;
	auto [end, error] = std::from_chars(value.data() + offset, value.data() + value.size(), result, base);
	return error == std::errc{} && end == value.data() + value.size() ?
		std::optional<int64_t>(result) : std::nullopt;
}

ConstantState combined_constant_state(const std::vector<Value> &values) {
	bool unknown = false;
	for (const auto &value : values) {
		if (value.constant == ConstantState::Runtime) return ConstantState::Runtime;
		if (value.constant == ConstantState::Unknown) unknown = true;
	}
	return unknown ? ConstantState::Unknown : ConstantState::Constant;
}

std::optional<std::string> reduced_text(const Value &value, char format = 's') {
	std::ostringstream stream;
	if (auto item = std::get_if<std::string>(&value.reduced)) return *item;
	if (auto item = std::get_if<int64_t>(&value.reduced)) {
		if (format == 'x' || format == 'X') {
			stream << std::hex;
			if (format == 'X') stream << std::uppercase;
		} else if (format == 'o') stream << std::oct;
		stream << *item;
		return stream.str();
	}
	if (auto item = std::get_if<double>(&value.reduced)) {
		stream << *item;
		return stream.str();
	}
	if (auto item = std::get_if<bool>(&value.reduced)) return *item ? "true" : "false";
	return std::nullopt;
}

std::optional<std::string> format_constant_string(std::string_view pattern, const Value &argument) {
	std::vector<const Value *> arguments;
	if (argument.array_literal) {
		for (const auto &element : argument.elements) arguments.push_back(&element);
	} else {
		arguments.push_back(&argument);
	}
	std::string result;
	size_t argument_index = 0;
	for (size_t index = 0; index < pattern.size(); ++index) {
		if (pattern[index] != '%') {
			result += pattern[index];
			continue;
		}
		if (++index >= pattern.size()) return std::nullopt;
		if (pattern[index] == '%') {
			result += '%';
			continue;
		}
		while (index < pattern.size() && (pattern[index] == '-' || pattern[index] == '+' ||
				pattern[index] == '0' || pattern[index] == ' ' || pattern[index] == '.')) ++index;
		while (index < pattern.size() && std::isdigit(static_cast<unsigned char>(pattern[index]))) ++index;
		if (index >= pattern.size() || argument_index >= arguments.size()) return std::nullopt;
		auto specifier = pattern[index];
		if (specifier != 's' && specifier != 'd' && specifier != 'i' && specifier != 'o' &&
				specifier != 'x' && specifier != 'X' && specifier != 'f') return std::nullopt;
		auto replacement = reduced_text(*arguments[argument_index++], specifier);
		if (!replacement) return std::nullopt;
		result += *replacement;
	}
	return argument_index == arguments.size() ? std::optional<std::string>(std::move(result)) : std::nullopt;
}

bool constant_math_utility(std::string_view name) {
	static const std::unordered_set<std::string_view> functions = {
		"sin", "cos", "tan", "sinh", "cosh", "tanh", "asin", "acos", "atan", "atan2",
		"asinh", "acosh", "atanh", "sqrt", "fmod", "fposmod", "posmod", "floor", "floorf",
		"floori", "ceil", "ceilf", "ceili", "round", "roundf", "roundi", "abs", "absf", "absi",
		"sign", "signf", "signi", "snapped", "snappedf", "snappedi", "pow", "log", "exp",
		"is_nan", "is_inf", "is_equal_approx", "is_zero_approx", "is_finite", "ease", "step_decimals",
		"lerp", "lerpf", "cubic_interpolate", "cubic_interpolate_angle", "cubic_interpolate_in_time",
		"cubic_interpolate_angle_in_time", "bezier_interpolate", "bezier_derivative", "angle_difference",
		"lerp_angle", "inverse_lerp", "remap", "smoothstep", "move_toward", "rotate_toward",
		"deg_to_rad", "rad_to_deg", "linear_to_db", "db_to_linear", "wrap", "wrapi", "wrapf",
		"max", "maxi", "maxf", "min", "mini", "minf", "clamp", "clampi", "clampf",
		"nearest_po2", "pingpong",
	};
	return functions.contains(name);
}

bool foldable_builtin_constructor(std::string_view name) {
	static const std::unordered_set<std::string_view> reference_backed = {
		"Object", "PackedByteArray", "PackedInt32Array", "PackedInt64Array",
		"PackedFloat32Array", "PackedFloat64Array", "PackedStringArray", "PackedVector2Array",
		"PackedVector3Array", "PackedColorArray", "PackedVector4Array",
	};
	return !reference_backed.contains(name);
}

} // namespace

class SemanticAnalyzerImpl {
public:
	SemanticAnalyzerImpl(const Workspace &p_workspace, const Document &p_document,
			const WarningSuppressions &p_suppressions) :
			workspace(p_workspace), document(p_document), suppressions(p_suppressions) {}

	std::vector<Diagnostic> run() {
		if (trim(document.lexical().masked_text(document.source(), 0, document.source().size())).empty() &&
				document.lexical().spans().end() == std::find_if(document.lexical().spans().begin(), document.lexical().spans().end(),
					[](const auto &span) { return span.kind != SourceLexicalKind::Comment; }))
			warn("empty-file", "Empty script file.", {{0, 0}, {0, 0}});
		collect_member_constants(document.syntax_root());
		detect_declaration_cycles();
		for (const auto &id : member_constant_order) resolve_member_constant(id);
		analyze_class_container(document.syntax_root());
		validate_classes();
		walk_syntax(document.syntax_root(), [&](const SyntaxNode &node) {
			if ((node.kind == "name" || node.kind == "get_node") && confusable_identifier(document.text(node)))
				warn("confusable-identifier", "Identifier contains visually confusable characters.", node.range);
			return true;
		});
		return std::move(diagnostics);
	}

private:
	const Workspace &workspace;
	const Document &document;
	const ClassRecord *current_class = nullptr;
	std::vector<Scope> scopes;
	std::vector<Diagnostic> diagnostics;
	WarningSuppressions suppressions;
	struct ConstantDeclaration {
		const SyntaxNode *node = nullptr;
		const SyntaxNode *value = nullptr;
		const Symbol *symbol = nullptr;
		const ClassRecord *owner = nullptr;
	};
	std::unordered_map<std::string, ConstantDeclaration> member_constants;
	std::vector<std::string> member_constant_order;
	std::unordered_map<std::string, Value> resolved_constants;
	std::unordered_set<std::string> resolving_constants;
	std::unordered_set<std::string> reported_constant_cycles;
	struct FunctionBindings {
		std::vector<std::shared_ptr<Binding>> declarations;
		bool damaged = false;
	};
	std::vector<FunctionBindings> functions;
	bool static_context = false;
	std::string current_function;
	std::unordered_set<std::string> used_members;
	std::unordered_set<std::string> cyclic_declarations;
	std::vector<std::unordered_map<std::string, Position>> pending_locals;
	std::vector<Range> active_blocks;

	Value constant_value(ResolvedType type, ReducedValue reduced = {}) const {
		Value result{std::move(type), {}, true, false};
		result.constant = ConstantState::Constant;
		result.reduced = std::move(reduced);
		return result;
	}

	const Symbol *constant_symbol(const SyntaxNode &node, const ClassRecord *owner) const {
		if (!owner) return nullptr;
		auto *name = field(node, "name");
		if (!name) return nullptr;
		auto spelling = text(document, *name);
		for (const auto &member : owner->members) {
			if (member.kind == SymbolKind::Constant && member.name == spelling &&
					member.range.start == node.range.start) return &member;
		}
		return nullptr;
	}

	void collect_member_constants(const SyntaxNode &container) {
		for (const auto &node : container.children) {
			if (node.kind == "const_statement" && !node.has_error) {
				auto *owner = document.class_at(node.range.start);
				auto *symbol = constant_symbol(node, owner);
				if (auto *value = field(node, "value"); symbol && value) {
					member_constants[symbol->id] = {&node, value, symbol, owner};
					member_constant_order.push_back(symbol->id);
				}
			} else if (node.kind == "class_definition") {
				if (auto *body = field(node, "body")) collect_member_constants(*body);
			}
		}
	}

	void detect_declaration_cycles() {
		struct Declaration { const Symbol *symbol; const ClassRecord *owner; const SyntaxNode *expression; };
		std::vector<Declaration> declarations;
		std::unordered_map<std::string, size_t> indices;
		auto position_key = [](Position position) { return (uint64_t(position.line) << 32) | position.character; };
		std::unordered_map<uint64_t, const SyntaxNode *> syntax_declarations;
		walk_syntax(document.syntax_root(), [&](const SyntaxNode &node) {
			if (node.kind == "variable_statement" || node.kind == "const_statement" || node.kind == "function_definition" || node.kind == "enum_definition" || node.kind == "enumerator")
				if (auto *name = field(node, node.kind == "enumerator" ? "left" : "name")) syntax_declarations[position_key(name->range.start)] = &node;
			return true;
		});
		for (const auto &record : document.classes()) for (const auto &symbol : record.members) {
			if (symbol.kind != SymbolKind::Constant && symbol.kind != SymbolKind::Variable && symbol.kind != SymbolKind::Enum && symbol.kind != SymbolKind::Method) continue;
			const SyntaxNode *expression = nullptr;
			if (auto found = syntax_declarations.find(position_key(symbol.selection_range.start)); found != syntax_declarations.end()) {
				const auto &node = *found->second;
				expression = symbol.kind == SymbolKind::Method ? field(node, "parameters") : symbol.kind == SymbolKind::Enum ? &node : field(node, node.kind == "enumerator" ? "right" : "value");
			}
			indices[symbol.id] = declarations.size();
			declarations.push_back({&symbol, &record, expression});
		}
		std::vector<std::vector<size_t>> edges(declarations.size()), reverse(declarations.size());
		for (size_t index = 0; index < declarations.size(); ++index) {
			const auto &declaration = declarations[index];
			auto depend = [&](const std::string &id) { if (auto target = indices.find(id); target != indices.end()) edges[index].push_back(target->second); };
			if (declaration.symbol->kind == SymbolKind::Method) {
				if (auto *base = workspace.find_class(declaration.owner->base_class_id))
					if (auto *parent = workspace.find_member(*base, declaration.symbol->name)) depend(parent->id);
			}
			std::unordered_set<const SyntaxNode *> member_names;
			if (declaration.expression) walk_syntax(*declaration.expression, [&](const SyntaxNode &node) {
				if (node.kind == "attribute") for (size_t i = 1; i < node.children.size(); ++i) {
					const auto &part = node.children[i];
					if (part.kind == "identifier") member_names.insert(&part);
					if (part.kind == "attribute_call") {
						if (auto *name = first_identifier(part)) member_names.insert(name);
						if (auto *arguments = field(part, "arguments")) {
							std::vector<std::string> stack;
							auto prefix = std::string(document.source().substr(node.start_byte, arguments->start_byte - node.start_byte));
							auto type = workspace.infer_expression(prefix, document, declaration.owner, node.range.start, stack);
							if (type.kind == TypeKind::Callable) depend(type.symbol_id);
						}
					}
				}
				return true;
			});
			if (declaration.expression) walk_syntax(*declaration.expression, [&](const SyntaxNode &node) {
				if (node.kind == "lambda") {
					if (auto *parameters = field(node, "parameters")) walk_syntax(*parameters, [&](const SyntaxNode &part) {
						if (part.kind == "identifier") if (auto *symbol = workspace.resolve_identifier(document, declaration.owner, text(document, part), part.range.start)) depend(symbol->id);
						return true;
					});
					return false;
				}
				if (node.kind == "identifier" && !member_names.contains(&node)) {
					if (auto *symbol = workspace.resolve_identifier(document, declaration.owner, text(document, node), node.range.start)) depend(symbol->id);
				}
				if (node.kind == "call") {
					const SyntaxNode *callee = nullptr;
					for (const auto &child : node.children) if (child.field != "arguments") { callee = &child; break; }
					if (callee) {
						std::vector<std::string> stack;
						auto type = workspace.infer_expression(text(document, *callee), document, declaration.owner, callee->range.start, stack);
						if (type.kind == TypeKind::Callable) depend(type.symbol_id);
					}
				}
				return true;
			});
			std::sort(edges[index].begin(), edges[index].end());
			edges[index].erase(std::unique(edges[index].begin(), edges[index].end()), edges[index].end());
			for (auto target : edges[index]) reverse[target].push_back(index);
		}
		// Iterative Kosaraju keeps long declaration chains off the C++ call stack.
		std::vector<bool> visited(declarations.size());
		std::vector<size_t> order;
		for (size_t root = 0; root < declarations.size(); ++root) {
			if (visited[root]) continue;
			std::vector<std::pair<size_t, size_t>> pending{{root, 0}};
			visited[root] = true;
			while (!pending.empty()) {
				auto &[node, next] = pending.back();
				if (next == edges[node].size()) { order.push_back(node); pending.pop_back(); continue; }
				auto target = edges[node][next++];
				if (!visited[target]) { visited[target] = true; pending.emplace_back(target, 0); }
			}
		}
		std::fill(visited.begin(), visited.end(), false);
		for (auto position = order.rbegin(); position != order.rend(); ++position) {
			if (visited[*position]) continue;
			std::vector<size_t> pending{*position}, component;
			visited[*position] = true;
			while (!pending.empty()) {
				auto node = pending.back(); pending.pop_back(); component.push_back(node);
				for (auto target : reverse[node]) if (!visited[target]) { visited[target] = true; pending.push_back(target); }
			}
			if (component.size() == 1 && std::find(edges[*position].begin(), edges[*position].end(), *position) == edges[*position].end()) continue;
			auto latest = *std::max_element(component.begin(), component.end(), [&](size_t a, size_t b) { return declarations[a].symbol->selection_range.start < declarations[b].symbol->selection_range.start; });
			for (auto node : component) cyclic_declarations.insert(declarations[node].symbol->id);
			add("cyclic-reference", "Could not resolve member: cyclic reference in declaration dependencies.", declarations[latest].symbol->selection_range);
		}
	}

	void report_invalid_constant(const SyntaxNode &node, const SyntaxNode &value) {
		auto *name = field(node, "name");
		if (!name) return;
		add("invalid-constant", "Assigned value for constant \"" + text(document, *name) +
			"\" isn't a constant expression.", value.range);
	}

	Value resolve_member_constant(const std::string &id) {
		if (cyclic_declarations.contains(id)) { Value result; result.suppress_invalid_constant = true; return result; }
		if (auto found = resolved_constants.find(id); found != resolved_constants.end()) return found->second;
		auto declaration = member_constants.find(id);
		if (declaration == member_constants.end()) return {};
		if (!resolving_constants.insert(id).second) {
			if (reported_constant_cycles.insert(id).second) {
				add("invalid-constant", "Could not resolve member \"" + declaration->second.symbol->name +
					"\": Cyclic reference.", declaration->second.value->range);
			}
			Value cycle;
			cycle.constant = ConstantState::Runtime;
			cycle.suppress_invalid_constant = true;
			return cycle;
		}
		auto *saved_class = current_class;
		current_class = declaration->second.owner;
		auto result = require_value(evaluate(*declaration->second.value), declaration->second.value->range);
		check_declared_assignment(*declaration->second.node, result);
		if (result.constant == ConstantState::Runtime && !result.suppress_invalid_constant) {
			report_invalid_constant(*declaration->second.node, *declaration->second.value);
		}
		current_class = saved_class;
		resolving_constants.erase(id);
		resolved_constants[id] = result;
		return result;
	}

	void warn(std::string code, std::string message, Range range) {
		auto level = workspace.warning_policy_.level(code, document.resource_path());
		if (level == WarningLevel::Ignore || suppressions.contains(code, range.start)) return;
		add(std::move(code), std::move(message), range,
			level == WarningLevel::Error ? DiagnosticSeverity::Error : DiagnosticSeverity::Warning);
	}

	bool uses_godot_4_8_rules() const {
		return workspace.target_version_ >= GodotVersion{4, 8, 0};
	}

	void warn_untyped_declaration(std::string_view kind, std::string_view name, Range range) {
		if (uses_godot_4_8_rules())
			warn("untyped-declaration", std::string(kind) + " \"" + std::string(name) + "\" has no static type.", range);
	}

	void warn_untyped_variable(const SyntaxNode &node) {
		if (node.kind == "const_statement" || field(node, "type")) return;
		if (auto *name = field(node, "name")) warn_untyped_declaration("Variable", document.text(*name), node.range);
	}

	void declare(const SyntaxNode &name, Value value, std::string unused = {}) {
		auto spelling = text(document, name);
		if (!functions.empty()) {
			if (!unused.empty()) {
				value.binding = std::make_shared<Binding>(Binding{spelling, unused, name.range});
				value.binding->function_depth = functions.size();
				functions.back().declarations.push_back(value.binding);
			}
			if (!functions.back().damaged && current_class) {
				const Symbol *shadow = nullptr;
				for (const auto &member : current_class->members) if (member.name == spelling) { shadow = &member; break; }
				std::string code;
				if (shadow) code = "shadowed-variable";
				else if (current_class->inheritance_error.empty() &&
					(workspace.find_member(*current_class, spelling) || (spelling != "script" && workspace.native_api_.find_member(workspace.native_base(*current_class), spelling))))
					code = "shadowed-variable-base-class";
				else if (workspace.global_classes_.contains(spelling) || workspace.autoloads_.contains(spelling) ||
					workspace.native_api_.has_class(spelling) || workspace.native_api_.has_global_symbol(spelling) ||
					workspace.native_api_.find_utility_function(spelling) || find_gdscript_builtin_function(spelling))
					code = "shadowed-global-identifier";
				if (!code.empty()) warn(code, "The local declaration \"" + spelling + "\" shadows an existing declaration.", name.range);
			}
		}
		if (!pending_locals.empty()) {
			for (size_t i = 0; i + 1 < pending_locals.size(); ++i) if (auto future = pending_locals[i].find(spelling); future != pending_locals[i].end() && name.range.start < future->second)
				warn("confusable-local-declaration", "Variable is declared below in a parent block.", name.range);
			pending_locals.back().erase(spelling);
		}
		scopes.back()[spelling] = std::move(value);
	}

	void finish_function() {
		if (!functions.back().damaged) for (const auto &binding : functions.back().declarations) {
			if (!binding->read && !binding->name.starts_with('_'))
				warn(binding->warning, "The declaration \"" + binding->name + "\" is never used.", binding->range);
		}
		functions.pop_back();
	}


	void add(std::string code, std::string message, Range range,
			DiagnosticSeverity severity = DiagnosticSeverity::Error) {
		diagnostics.emplace_back(std::move(code), std::move(message), range, severity);
	}

	CallableSignature script_signature(const Symbol &function) const {
		CallableSignature result;
		result.return_type = function.declared_type.empty() ? "Variant" : function.declared_type;
		if (function.declared_type.empty()) {
			std::vector<std::string> stack;
			auto type = workspace.callable_return_type(function, document, stack);
			result.return_type = type.kind == TypeKind::ScriptClass ? type.symbol_id : type.display();
		}
		for (const auto &child : function.children) {
			if (!child.is_parameter) continue;
			if (child.is_variadic) {
				result.is_vararg = true;
				continue;
			}
			result.arguments.push_back({child.name, child.declared_type.empty() ? "Variant" : child.declared_type,
				!child.initializer.empty()});
			result.arguments.back().hard_type = !child.declared_type.empty() || child.is_inferred;
		}
		return result;
	}

	CallableSignature syntax_signature(const SyntaxNode &function) const {
		CallableSignature result;
		if (auto *return_type = field(function, "return_type")) result.return_type = text(document, *return_type);
		else result.return_type = "Variant";
		if (auto *parameters = field(function, "parameters")) for (const auto &parameter : parameters->children) {
			if (parameter.kind == "variadic_parameter") {
				result.is_vararg = true;
				continue;
			}
			auto *identifier = first_identifier(parameter);
			if (!identifier) continue;
			auto *type_node = field(parameter, "type");
			result.arguments.push_back({text(document, *identifier), type_node ? text(document, *type_node) : "Variant",
				field(parameter, "value") != nullptr});
		}
		return result;
	}

	ResolvedType inherited_return_constraint(const Symbol &function, const ClassRecord &owner) const {
		auto *base = workspace.find_class(owner.base_class_id);
		while (base) {
			auto *parent = workspace.find_member(*base, function.name);
			if (!parent) {
				if (!uses_godot_4_8_rules()) return {};
				break;
			}
			auto declaring = workspace.symbol_owners_.find(parent->id);
			auto *context = declaring == workspace.symbol_owners_.end() ? base : workspace.find_class(declaring->second);
			if (!parent->declared_type.empty()) return workspace.type_from_name(parent->declared_type, context);
			if (!uses_godot_4_8_rules() || !context || parent->kind != SymbolKind::Method) return {};
			base = workspace.find_class(context->base_class_id);
		}
		if (auto *native = workspace.native_api_.find_member(workspace.native_base(owner), function.name);
				native && native->signature) {
			return workspace.type_from_name(native->signature->return_type, &owner);
		}
		return {};
	}

	Value symbol_value(const Symbol &symbol, Position position) {
		used_members.insert(symbol.id);
		if (symbol.kind == SymbolKind::Constant) {
			if (member_constants.contains(symbol.id)) { auto value = resolve_member_constant(symbol.id); value.immutable = true; return value; }
		}
		Value result;
		result.immutable = symbol.kind == SymbolKind::Constant || symbol.kind == SymbolKind::Enum || symbol.kind == SymbolKind::Event;
		result.resolved = true;
		result.enum_namespace = symbol.kind == SymbolKind::Enum;
		result.hard_type = symbol.kind != SymbolKind::Variable || symbol.is_inferred || !symbol.declared_type.empty();
		if (symbol.kind == SymbolKind::Method || symbol.kind == SymbolKind::Constructor) {
			result.immutable = true;
			result.hard_type = true;
			result.type = {TypeKind::Callable, "Callable", symbol.id};
			result.callable = true;
			result.constant = ConstantState::Runtime;
			result.signatures.push_back(script_signature(symbol));
			result.explicit_return_type = !symbol.declared_type.empty();
			if (uses_godot_4_8_rules() && symbol.kind == SymbolKind::Method && !result.explicit_return_type)
				result.untyped_script_callable = &symbol;
			if (auto *owner_document = workspace.find_document(symbol.uri)) {
				walk_syntax(owner_document->syntax_root(), [&](const SyntaxNode &node) {
					if (!symbol.range.contains(node.range.start) && !node.range.contains(symbol.range.start)) return false;
					if (node.kind == "lambda") return false;
					if (node.kind == "await_expression" && symbol.range.contains(node.range.start)) result.coroutine = true;
					return true;
				});
			}
			if (auto owner = workspace.symbol_owners_.find(symbol.id); owner != workspace.symbol_owners_.end()) {
				result.callable_context_id = owner->second;
			}
			return result;
		}
		std::vector<std::string> stack;
		result.type = workspace.type_of_symbol(symbol, document, position, stack);
		if (!symbol.enum_owner.empty()) {
			result.type = {TypeKind::Enum, symbol.enum_owner.substr(symbol.enum_owner.rfind("::") + 2), symbol.enum_owner};
			if (auto integer = integer_literal_value(symbol.initializer)) result.reduced = *integer;
		}
		if (symbol.kind == SymbolKind::Constant || symbol.kind == SymbolKind::Enum ||
				symbol.kind == SymbolKind::Class) {
			result.constant = ConstantState::Constant;
			if (symbol.kind == SymbolKind::Constant) {
				if (auto value = string_literal_value(symbol.initializer)) result.reduced = *value;
			}
		} else {
			result.constant = ConstantState::Runtime;
		}
		if (!result.hard_type) {
			std::vector<std::string> stack;
			result.type = workspace.hinted_type_of_symbol(symbol, document, position, stack);
		}
		return result;
	}

	Value resolve_name(std::string_view name, Position position, bool call_target, Range range,
			bool read = true, bool allow_pseudo_type = false) {
		if (name.empty()) return {};
		for (size_t i = 0; i < pending_locals.size(); ++i) if (pending_locals[i].contains(std::string(name))) {
			bool locally_bound = false;
			for (const auto &scope : scopes) if (auto found = scope.find(std::string(name)); found != scope.end() && found->second.binding && active_blocks[i].contains(found->second.binding->range.start)) locally_bound = true;
			if (!locally_bound) warn("confusable-local-usage", "Identifier will be shadowed below in this block.", range);
			break;
		}
		for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
			if (auto found = scope->find(std::string(name)); found != scope->end()) {
				if (found->second.binding && read) {
					found->second.binding->read = true;
					if (!found->second.binding->assigned && !found->second.binding->default_initialized) warn("unassigned-variable", "Variable is used before being assigned.", range);
				}
				if (call_target && !found->second.callable) {
					if (auto *utility = workspace.native_api_.find_utility_function(name)) {
						auto result = Value{{TypeKind::Callable, "Callable", "utility:" + std::string(name)}, {*utility}, true, true};
						result.constant = ConstantState::Constant;
						return result;
					}
					if (auto *builtin = find_gdscript_builtin_function(name)) {
						return {{TypeKind::Callable, "Callable", "builtin:" + std::string(name)}, {builtin->signature}, true, true};
					}
				}
				return found->second;
			}
		}
		if (name == "self" && current_class) {
			auto result = Value{{TypeKind::ScriptClass, current_class->symbol.name, current_class->symbol.id, true}, {}, true, false};
			result.constant = ConstantState::Unknown;
			return result;
		}
		if (name == "super" && current_class && !current_class->base_class_id.empty()) {
			if (call_target) {
				if (auto *base = workspace.find_class(current_class->base_class_id))
					if (auto *method = workspace.find_member(*base, current_function)) return symbol_value(*method, position);
			}
			if (current_class->base_class_id.starts_with("native:")) {
				return {{TypeKind::NativeClass, current_class->base_class_id.substr(7), current_class->base_class_id, true}, {}, true, false};
			}
			auto *base = workspace.find_class(current_class->base_class_id);
			if (base) {
				auto result = Value{{TypeKind::ScriptClass, base->symbol.name, base->symbol.id, true}, {}, true, false};
				result.superclass_receiver = true;
				return result;
			}
		}
		if (name == "new" && current_class) {
			Value result{{TypeKind::Callable, "Callable"}, {}, true, true};
			auto *constructor = workspace.find_member(*current_class, "_init");
			if (constructor) result.signatures.push_back(script_signature(*constructor));
			else result.signatures.push_back({});
			for (auto &signature : result.signatures) signature.return_type = current_class->symbol.id;
			result.callable_context_id = current_class->symbol.id;
			return result;
		}
		if (current_class) {
			if (auto *member = workspace.find_member(*current_class, name)) {
				if (static_context && !is_type_level_member(*member)) add("static-instance-access", "Cannot access a non-static member from a static context.", range);
				auto result = symbol_value(*member, position);
				if (call_target && !result.callable) {
					if (auto *utility = workspace.native_api_.find_utility_function(name)) return {{TypeKind::Callable, "Callable", "utility:" + std::string(name)}, {*utility}, true, true};
					if (auto *builtin = find_gdscript_builtin_function(name)) return {{TypeKind::Callable, "Callable", "builtin:" + std::string(name)}, {builtin->signature}, true, true};
				}
				if (call_target && result.callable) {
					if (auto *utility = workspace.native_api_.find_utility_function(name)) result.signatures.push_back(*utility);
					if (auto *builtin = find_gdscript_builtin_function(name)) result.signatures.push_back(builtin->signature);
				}
				return result;
			}
			if (auto *member = workspace.find_lexical_member(*current_class, name)) return symbol_value(*member, position);
			auto native = workspace.native_base(*current_class);
			if (!native.empty()) {
				if (auto *member = workspace.native_api_.find_member(native, name)) return native_member_value(*member);
			}
		}
		if (auto found = workspace.autoloads_.find(std::string(name)); found != workspace.autoloads_.end()) {
			auto type = workspace.type_from_name(workspace.resolve_path_reference(found->second, document.resource_path()), current_class);
			type.instance = true;
			return {type, {}, true, false};
		}
		if (auto singleton = workspace.native_api_.singleton_type(name)) {
			return {{TypeKind::NativeClass, *singleton, "native:" + *singleton, true}, {}, true, false};
		}
		if (auto *utility = workspace.native_api_.find_utility_function(name)) {
			auto result = Value{{TypeKind::Callable, "Callable", "utility:" + std::string(name)}, {*utility}, true, true};
			result.constant = ConstantState::Constant;
			return result;
		}
		if (auto *builtin = find_gdscript_builtin_function(name)) {
			return {{TypeKind::Callable, "Callable", "builtin:" + std::string(name)}, {builtin->signature}, true, true};
		}
		if (name == "range") {
			return {{TypeKind::Callable, "Callable", "intrinsic:range"}, {
				{"Array", {{"end", "int", false}}, false},
				{"Array", {{"start", "int", false}, {"end", "int", false}}, false},
				{"Array", {{"start", "int", false}, {"end", "int", false}, {"step", "int", false}}, false},
			}, true, true};
		}
		if (name == "assert") {
			return {{TypeKind::Callable, "Callable", "intrinsic:assert"}, {{"void", {{"condition", "bool", false}, {"message", "String", true}}, false}}, true, true};
		}
		if (name == "load" || name == "preload") {
			return {{TypeKind::Callable, "Callable"}, {{"Variant", {{"path", "String", false}}, false}}, true, true};
		}
		if (workspace.native_api_.is_global_enum(name)) {
			auto result = constant_value({TypeKind::Enum, std::string(name), "global:" + std::string(name), false});
			result.enum_namespace = true;
			return result;
		}
		if (auto enumeration = workspace.native_api_.global_enum_for_value(name)) {
			auto result = constant_value({TypeKind::Enum, *enumeration, "global:" + *enumeration, false});
			if (auto value = workspace.native_api_.global_enum_value(name)) result.reduced = *value;
			return result;
		}
		if (workspace.native_api_.has_global_symbol(name) || name == "PI" || name == "TAU" || name == "INF" || name == "NAN") {
			return constant_value({TypeKind::Builtin, "float"});
		}
		auto type = workspace.type_from_name(std::string(name), current_class);
		if (type.known()) {
			// Godot only permits builtin and pseudo-types as the base of a call or
			// member/subscript access. Native and script classes are ordinary
			// metatype values, so expressions such as `Object` remain valid.
			if (!allow_pseudo_type) {
				if (name == "Variant") {
					add("undefined-identifier", "Identifier \"Variant\" is not declared in the current scope.", range);
					return {};
				}
				if (type.kind == TypeKind::Builtin || type.kind == TypeKind::Callable || type.kind == TypeKind::Signal) {
					add("invalid-type", "Builtin type cannot be used as a name on its own.", range);
					return {};
				}
			}
			type.instance = false;
			Value result{type, {}, true, false};
			// Bare global/native classes are runtime metatype values. Lexical
			// inner classes and preload aliases resolve through symbol_value above
			// and remain valid constant initializers.
			result.constant = type.kind == TypeKind::ScriptClass || type.kind == TypeKind::NativeClass ?
				ConstantState::Runtime : ConstantState::Constant;
			if (type.kind == TypeKind::Builtin || type.kind == TypeKind::Callable || type.kind == TypeKind::Signal) {
				if (auto *constructors = workspace.native_api_.constructors(type.name)) {
					result.signatures = *constructors;
					for (auto &signature : result.signatures) signature.return_type = type.name;
					result.callable = !result.signatures.empty();
				}
				if (type.kind == TypeKind::Callable && result.signatures.empty()) {
					result.signatures.push_back({"Callable", {}, false});
					result.callable = true;
				}
			}
			return result;
		}
		add(call_target ? "undefined-function" : "undefined-identifier",
			(call_target ? "Function \"" : "Identifier \"") + std::string(name) +
			(call_target ? "()\" is not declared in the current scope." : "\" is not declared in the current scope."), range);
		return {};
	}

	Value native_member_value(const NativeMember &member) const {
		Value result;
		result.resolved = true;
		result.immutable = member.kind == SymbolKind::Constant || member.kind == SymbolKind::Enum || member.kind == SymbolKind::Event || member.read_only.value_or(false);
		if (member.kind == SymbolKind::Enum) {
			result.enum_namespace = true;
			result.type = {TypeKind::Enum, member.name, "nativeenum:" + member.owner + "." + member.name, false};
		} else if (member.kind == SymbolKind::Event) {
			result.type = {TypeKind::Signal, "Signal"};
			if (member.signature) for (const auto &parameter : member.signature->arguments) {
				auto argument = workspace.type_from_name(parameter.type, current_class);
				result.type.signal_arguments.push_back(argument.known() ? argument : ResolvedType{TypeKind::Variant, "Variant"});
			}
		} else if (member.signature) {
			result.type = {TypeKind::Callable, "Callable"};
			result.signatures.push_back(*member.signature);
			result.explicit_return_type = true;
			result.callable = true;
		} else {
			result.type = member.kind == SymbolKind::Constant && member.type == "void" ?
				ResolvedType{TypeKind::Builtin, "int"} : workspace.type_from_name(member.type, current_class);
			if (!result.type.known()) result.type = {TypeKind::Variant, "Variant"};
		}
		if (member.kind == SymbolKind::Constant || member.kind == SymbolKind::Enum) {
			result.constant = ConstantState::Constant;
		} else {
			result.constant = ConstantState::Runtime;
		}
		result.native_property_copy = member.kind == SymbolKind::Property && !workspace.native_api_.is_builtin_class(member.owner) && result.type.kind == TypeKind::Builtin && result.type.name != "Array" && result.type.name != "Dictionary";
		return result;
	}

	void add_instance_member_access(std::string_view name, const ResolvedType &receiver,
			Range range, bool method) {
		add("instance-member-access", "Cannot access instance " +
			std::string(method ? "method \"" : "property \"") + std::string(name) +
			"\" on class \"" + receiver.display() + "\"; create an instance first.", range);
	}

	Value member_value(const Value &receiver, std::string_view name, Range range,
			MemberAccessKind access = MemberAccessKind::Property) {
		if (!receiver.resolved || !receiver.type.known()) return {};
		if (workspace.target_version_ >= GodotVersion{4, 7, 0} && receiver.native_property_copy)
			if (auto *method = workspace.native_api_.find_member(receiver.type.name, name); method && method->kind == SymbolKind::Method && !method->is_const)
				warn("confusable-temporary-modification", "This modifies a temporary copy of a native property.", range);
		if (receiver.type.kind == TypeKind::Callable && name == "call" && !receiver.signatures.empty()) {
			auto result = receiver;
			result.signatures = {{"Variant", {}, true, false}};
			return result;
		}
		if (receiver.type.kind == TypeKind::Variant && !receiver.type.instance && workspace.native_api_.is_global_enum("Variant." + std::string(name))) {
			auto result = constant_value({TypeKind::Enum, std::string(name), "global:Variant." + std::string(name), false});
			result.enum_namespace = true;
			return result;
		}
		if (receiver.type.kind == TypeKind::Variant || (receiver.type.kind == TypeKind::Builtin && receiver.type.name == "Dictionary" && !workspace.native_api_.find_member("Dictionary", name))) {
			if (receiver.type.kind == TypeKind::Variant && access == MemberAccessKind::Method) warn("unsafe-method-access",
				"Member is not present on the inferred type Variant.", range);
			Value result{{TypeKind::Variant, "Variant"}, {}, true, false};
			result.constant = receiver.constant;
			result.immutable = receiver.immutable;
			result.native_property_copy = receiver.native_property_copy;
			result.temporary_native_property = receiver.temporary_native_property;
			return result;
		}
		if (name == "new" && workspace.native_api_.singleton_type(receiver.type.name))
			add("singleton-instantiation", "Cannot construct an engine singleton.", range);
		if (name == "new" && !receiver.type.instance &&
			(receiver.type.kind == TypeKind::ScriptClass || receiver.type.kind == TypeKind::NativeClass)) {
			Value result{{TypeKind::Callable, "Callable"}, {}, true, true};
			auto native_name = receiver.type.name;
			if (receiver.type.kind == TypeKind::ScriptClass) {
				if (auto *record = workspace.find_class(receiver.type.symbol_id)) native_name = workspace.native_base(*record);
			}
			if (auto *native = workspace.native_api_.find_class(native_name); native && native->instantiable == false)
				add("abstract-instantiation", "Cannot construct a class based on abstract native class \"" + native_name + "\".", range);
			if (receiver.type.kind == TypeKind::ScriptClass) {
				auto *record = workspace.find_class(receiver.type.symbol_id);
				if (record && record->symbol.is_abstract) add("abstract-instantiation", "Cannot construct an abstract class.", range);
				auto *constructor = record ? workspace.find_member(*record, "_init") : nullptr;
				if (constructor) result.signatures.push_back(script_signature(*constructor));
				else result.signatures.push_back({});
				result.callable_context_id = receiver.type.symbol_id;
			} else if (auto *constructors = workspace.native_api_.constructors(receiver.type.name)) {
				result.signatures = *constructors;
				if (result.signatures.empty()) result.signatures.push_back({});
			} else {
				result.signatures.push_back({});
			}
			auto return_type = receiver.type.kind == TypeKind::ScriptClass ? receiver.type.symbol_id : receiver.type.name;
			for (auto &signature : result.signatures) signature.return_type = return_type;
			return result;
		}
		if (receiver.type.kind == TypeKind::ScriptClass) {
			if (auto *record = workspace.find_class(receiver.type.symbol_id)) {
				if (auto *member = workspace.find_member(*record, name)) {
					if (receiver.superclass_receiver && member->is_abstract && access == MemberAccessKind::Method) add("abstract-call", "Cannot call an abstract superclass implementation.", range);
					if (!receiver.type.instance && !is_type_level_member(*member)) {
						auto method = member->kind == SymbolKind::Method || member->kind == SymbolKind::Function ||
							member->kind == SymbolKind::Constructor;
						add_instance_member_access(name, receiver.type, range, method);
						Value result;
						result.constant = ConstantState::Runtime;
						return result;
					}
					if (receiver.type.instance && member->is_static && access == MemberAccessKind::Method && !(current_class && receiver.type.symbol_id == current_class->symbol.id && receiver.constant == ConstantState::Unknown)) warn("static-called-on-instance", "Static method called on an instance.", range);
					auto result = symbol_value(*member, range.start);
					result.hard_type = result.hard_type && receiver.hard_type;
					return result;
				}
				auto native = workspace.native_base(*record);
				if (!receiver.type.instance && !workspace.native_api_.find_member(native, name)) native = workspace.native_api_.has_class("GDScript") ? "GDScript" : "Script";
				if (!native.empty()) if (auto *member = workspace.native_api_.find_member(native, name)) {
					if (!receiver.type.instance && !is_type_level_member(*member)) {
						add_instance_member_access(name, receiver.type, range, member->signature.has_value());
						Value result;
						result.constant = ConstantState::Runtime;
						return result;
					}
					auto result = native_member_value(*member);
					result.hard_type = result.hard_type && receiver.hard_type;
					if (result.callable && !receiver.type.arguments.empty()) for (auto &signature : result.signatures) {
						if (signature.return_type == receiver.type.name) signature.return_type = receiver.type.display();
					}
					if (!result.callable && result.constant != ConstantState::Constant) result.constant = receiver.constant;
					return result;
				}
			}
		} else if (receiver.type.kind == TypeKind::NativeClass || receiver.type.kind == TypeKind::Builtin ||
			receiver.type.kind == TypeKind::Callable || receiver.type.kind == TypeKind::Signal) {
			if (auto *member = workspace.native_api_.find_member(receiver.type.name, name)) {
				if (!receiver.type.instance && receiver.type.kind == TypeKind::NativeClass &&
						!is_type_level_member(*member)) {
					add_instance_member_access(name, receiver.type, range, member->signature.has_value());
					Value result;
					result.constant = ConstantState::Runtime;
					return result;
				}
				if (receiver.type.instance && member->is_static && access == MemberAccessKind::Method && !(current_class && receiver.type.symbol_id == current_class->symbol.id && receiver.constant == ConstantState::Unknown)) warn("static-called-on-instance", "Static method called on an instance.", range);
				auto result = native_member_value(*member);
				result.hard_type = receiver.hard_type;
				if (receiver.type.kind == TypeKind::Builtin && receiver.type.name != "Array" && receiver.type.name != "Dictionary" && !receiver.type.name.starts_with("Packed")) result.binding = receiver.binding;
				result.immutable = result.immutable || receiver.immutable;
				result.temporary_native_property = receiver.native_property_copy || receiver.temporary_native_property;
				result.native_property_copy |= receiver.native_property_copy;
				result.hard_type = result.hard_type && receiver.hard_type;
				if (result.callable && !receiver.type.arguments.empty()) for (auto &signature : result.signatures) {
					if (signature.return_type == receiver.type.name) signature.return_type = receiver.type.display();
				}
				if (!result.callable && result.constant != ConstantState::Constant) result.constant = receiver.constant;
				return result;
			}
		} else if (receiver.type.kind == TypeKind::Enum) {
			if (receiver.type.symbol_id.starts_with("global:") && workspace.native_api_.global_enum_has_value(
					receiver.type.symbol_id.substr(7), name)) {
				return constant_value(receiver.type);
			}
			if (receiver.type.symbol_id.starts_with("nativeenum:")) {
				auto qualified = receiver.type.symbol_id.substr(11);
				auto separator = qualified.rfind('.');
				if (separator != std::string::npos && workspace.native_api_.enum_has_value(
						qualified.substr(0, separator), qualified.substr(separator + 1), name)) {
					return constant_value(receiver.type);
				}
			}
			for (const auto &[id, record] : workspace.classes_) {
				(void)id;
				for (const auto &member : record->members) if (member.id == receiver.type.symbol_id) {
					for (const auto &value : member.children) if (value.name == name) {
						auto result = symbol_value(value, range.start);
						result.type = receiver.type;
						result.enum_namespace = false;
						result.type.declaration_id = value.id;
						return result;
					}
				}
			}
			if (auto *member = workspace.native_api_.find_member("Dictionary", name)) {
				if (receiver.type.symbol_id.starts_with("global:") || receiver.type.symbol_id.starts_with("nativeenum:"))
					add("native-enum-as-value", "Native enums cannot be used as dictionaries.", range);
				else if (!member->is_const) add("enum-mutation", "Cannot call a non-const Dictionary method on an enum.", range);
				return native_member_value(*member);
			}
		}
		if (!receiver.hard_type && receiver.type.kind == TypeKind::Builtin) return {{TypeKind::Variant, "Variant"}, {}, true, false};
		if ((receiver.type.instance || (receiver.type.kind == TypeKind::ScriptClass && receiver.constant == ConstantState::Runtime)) && (receiver.type.kind == TypeKind::ScriptClass ||
				receiver.type.kind == TypeKind::NativeClass)) {
			auto method = access == MemberAccessKind::Method;
			warn(method ? "unsafe-method-access" : "unsafe-property-access",
				(method ? "Method \"" : "Property \"") + std::string(name) +
				"\" is not present on type \"" + receiver.type.display() + "\" (but may be present on a subtype).", range);
			return {};
		}
		add("unknown-member", "Member \"" + std::string(name) + "\" does not exist on type \"" +
			receiver.type.display() + "\".", range);
		return {};
	}

	Value require_value(Value value, Range range) {
		if (value.enum_namespace && (value.type.symbol_id.starts_with("nativeenum:") || value.type.symbol_id.starts_with("global:")))
			add("native-enum-as-value", "Native enums cannot be used on their own.", range);
		if (value.resolved && value.type.kind == TypeKind::Void) {
			add("void-value", "Cannot use the result of a call that returns void.", range);
			return {};
		}
		return value;
	}

	bool compatible_value(const ResolvedType &expected, const Value &value) const {
		if (!value.hard_type) return true;
		if (expected.name == "Dictionary" && expected.arguments.size() == 2 && value.dictionary_literal) {
			for (size_t i = 0; i < value.elements.size(); ++i)
				if (!compatible_value(expected.arguments[i % 2], value.elements[i])) return false;
			return true;
		}
		if (expected.name == "Array" && !expected.arguments.empty() && value.array_literal) {
			for (const auto &element : value.elements) if (!compatible_value(expected.arguments.front(), element)) return false;
			return true;
		}
		return !value.resolved || workspace.is_assignable(expected, value.type) || workspace.is_potential_downcast(expected, value.type);
	}

	bool check_array(const ResolvedType &expected, const Value &value, const SyntaxNode &source) {
		if (expected.name == "Dictionary" && expected.arguments.size() == 2 && value.dictionary_literal) {
			if (!compatible_value(expected, value)) add("type-mismatch", "Dictionary key or value is incompatible with its declared type.", source.range);
			return true;
		}
		if (expected.name != "Array" || expected.arguments.empty() || !value.array_literal) return false;
		const SyntaxNode *array = &source;
		while (array->kind == "parenthesized_expression" && !array->children.empty()) array = &array->children.front();
		size_t index = 0;
		for (const auto &element : array->children) {
			if (element.kind == "comment") continue;
			if (index >= value.elements.size()) break;
			const auto &actual = value.elements[index++];
			if (check_array(expected.arguments.front(), actual, element)) continue;
			if (!compatible_value(expected.arguments.front(), actual))
				add("type-mismatch", "Array element of type \"" + actual.type.display() + "\" is incompatible with \"" + expected.arguments.front().display() + "\".", element.range);
		}
		return true;
	}

	std::string operation(const SyntaxNode &node) const {
		auto left = field(node, "left"), right = field(node, "right");
		if (!left || !right || right->start_byte < left->end_byte) return {};
		auto source = std::string_view(document.source()).substr(left->end_byte, right->start_byte - left->end_byte);
		std::string result;
		bool comment = false;
		for (char c : source) {
			if (c == '\n') comment = false;
			if (c == '#') comment = true;
			if (!comment && c != '\\' && !std::isspace(static_cast<unsigned char>(c))) result += c;
		}
		if (result == "isnot") return "is not";
		if (result == "notin") return "not in";
		return result;
	}

	Value cast_result(const SyntaxNode &node, Value source, std::string target_name = {}) {
		auto left = field(node, "left"), right = field(node, "right");
		if (!left || !right) return {};
		if (target_name.empty()) target_name = text(document, *right);
		auto target = resolve_type_name(target_name);
		if (!target.known()) {
			add("unknown-type", "Could not find cast type \"" + text(document, *right) + "\".", right->range);
			return {};
		}
		if (!source.resolved || !source.type.known()) return {};
		if ((!source.hard_type || source.type.kind == TypeKind::Variant) && target.kind != TypeKind::Variant)
			warn("unsafe-cast", "Expression has an uncertain type and cannot be guaranteed to match the cast.", node.range);
		if (source.hard_type && source.type.kind != TypeKind::Variant && target.kind != TypeKind::Enum && !workspace.is_assignable(target, source.type) && !workspace.is_potential_downcast(target, source.type)) {
			add("invalid-cast", "Cannot cast \"" + source.type.display() + "\" to \"" + target.display() + "\".", node.range);
			return {};
		}
		if (target.kind == TypeKind::Enum) if (auto number = std::get_if<int64_t>(&source.reduced); number && !enum_has_value(target, *number))
			warn("int-as-enum-without-match", "Integer does not match any value in the target enum.", node.range);
		target.instance = true;
		Value result{target, {}, true, false};
		result.constant = source.constant;
		result.reduced = source.reduced;
		return result;
	}

	std::vector<const SyntaxNode *> argument_nodes(const SyntaxNode *arguments) const {
		std::vector<const SyntaxNode *> result;
		if (!arguments) return result;
		for (const auto &child : arguments->children) if (child.kind != "comment") result.push_back(&child);
		return result;
	}

	Value call_result(const Value &callee, const std::vector<Value> &arguments, ResolvedType type) const {
		Value result{std::move(type), {}, true, false};
		result.coroutine = callee.coroutine;
		result.explicit_return_type = callee.explicit_return_type;
		result.untyped_script_callable = callee.untyped_script_callable;
		if (result.untyped_script_callable) result.callable_context_id = callee.callable_context_id;
		result.suppress_invalid_constant = std::any_of(arguments.begin(), arguments.end(),
			[](const Value &argument) { return argument.suppress_invalid_constant; });
		if (combined_constant_state(arguments) != ConstantState::Constant) return result;
		bool constant_call = false;
		if (callee.type.symbol_id.starts_with("utility:")) {
			constant_call = constant_math_utility(callee.type.symbol_id.substr(8));
		} else if (callee.type.symbol_id.starts_with("builtin:")) {
			constant_call = true; // char(), is_instance_of(), and len() are constant in Godot 4.6.
		} else if (callee.callable && callee.type.kind == TypeKind::Builtin && !callee.type.instance) {
			constant_call = foldable_builtin_constructor(callee.type.name);
		}
		if (!constant_call) return result;
		result.constant = ConstantState::Constant;
		if (callee.type.kind == TypeKind::Builtin &&
				(callee.type.name == "String" || callee.type.name == "StringName" || callee.type.name == "NodePath")) {
			if (arguments.empty()) result.reduced = std::string{};
			else if (arguments.size() == 1) {
				if (auto value = std::get_if<std::string>(&arguments.front().reduced)) result.reduced = *value;
			}
		}
		return result;
	}

	void check_constant_call_arguments(const Value &callee, const std::vector<Value> &values,
			const std::vector<const SyntaxNode *> &nodes, Range range) {
		if (!uses_godot_4_8_rules() || values.empty() || combined_constant_state(values) != ConstantState::Constant) return;
		if (callee.type.symbol_id == "builtin:char" && values.size() == 1) {
			if (auto code = std::get_if<int64_t>(&values.front().reduced);
					code && (*code <= 0 || (*code >= 0xd800 && *code <= 0xdfff) || *code > 0x10ffff)) {
				add("invalid-character-code", "Invalid argument for \"char()\" function: " + std::to_string(*code) +
						" is not a valid character code.", range);
			}
		}
		if (callee.type.kind != TypeKind::Builtin || callee.type.name != "Color" || callee.type.instance || values.size() > 2) return;
		auto code = std::get_if<std::string>(&values.front().reduced);
		if (!code || values.front().type.name != "String" || is_html_color(*code)) return;
		auto *color = workspace.native_api_.find_class("Color");
		if (!color) return;
		auto name = normalized_color_name(*code);
		bool has_named_colors = false;
		for (const auto &[member_name, member] : color->members) {
			if (member.kind != SymbolKind::Constant) continue;
			has_named_colors = true;
			if (normalized_color_name(member_name) == name) return;
		}
		if (has_named_colors) add("invalid-color-code", "Invalid color code \"" + *code + "\".", nodes.front()->range);
	}

	Value call_value(Value callee, const SyntaxNode *arguments, Range range) {
		auto nodes = argument_nodes(arguments);
		std::vector<Value> values;
		for (auto *node : nodes) values.push_back(require_value(evaluate(*node), node->range));
		if (!callee.resolved || std::any_of(values.begin(), values.end(), [](const Value &value) { return !value.resolved; })) return {};
		if (!values.empty() && values.front().hard_type && values.front().type.kind != TypeKind::Variant) {
			auto type = values.front().type.name;
			if (callee.type.symbol_id == "utility:floor" && type != "int" && type != "float" && !type.starts_with("Vector")) add("argument-type", "floor() requires a numeric or vector argument.", range);
			if (callee.type.symbol_id == "builtin:len" && type != "Array" && type != "Dictionary" && type != "String" && type != "StringName" && !type.starts_with("Packed")) add("argument-type", "Value cannot provide a length.", range);
		}
		if (callee.type.symbol_id == "intrinsic:assert" && !values.empty() && values.front().constant == ConstantState::Constant) {
			std::optional<bool> truth;
			if (auto value = std::get_if<bool>(&values.front().reduced)) truth = *value;
			else if (auto value = std::get_if<int64_t>(&values.front().reduced)) truth = *value != 0;
			else if (auto value = std::get_if<double>(&values.front().reduced)) truth = *value != 0;
			else if (auto value = std::get_if<std::string>(&values.front().reduced)) truth = !value->empty();
			if (truth && (*truth || argument_nodes(arguments).front()->kind != "false")) warn(*truth ? "assert-always-true" : "assert-always-false", "Assertion condition is constant.", range);
		}
		if (!callee.callable && callee.type.kind == TypeKind::Variant) return {{TypeKind::Variant, "Variant"}, {}, true, false};
		if (!callee.callable) {
			if (callee.type.kind != TypeKind::Variant && callee.type.known()) {
				add("not-callable", "A value of type \"" + callee.type.display() + "\" is not callable.", range);
			}
			return {};
		}
		auto *signature_context = callee.callable_context_id.empty() ? current_class :
			workspace.find_class(callee.callable_context_id);
		std::vector<const CallableSignature *> arity_matches;
		for (const auto &signature : callee.signatures) {
			size_t minimum = 0;
			for (const auto &argument : signature.arguments) if (!argument.has_default) ++minimum;
			if (!signature.arity_known) minimum = 0;
			auto maximum = signature.is_vararg || !signature.arity_known ?
				std::numeric_limits<size_t>::max() : signature.arguments.size();
			if (nodes.size() >= minimum && nodes.size() <= maximum) arity_matches.push_back(&signature);
		}
		if (arity_matches.empty()) {
			add("argument-count", "No callable overload accepts " + std::to_string(nodes.size()) + " argument(s).", range);
			return {};
		}
		for (auto *signature : arity_matches) {
			bool compatible = true;
			for (size_t index = 0; index < values.size() && index < signature->arguments.size(); ++index) {
				auto expected = workspace.type_from_name(signature->arguments[index].type, signature_context);
				if (expected.known() && values[index].type.known() && values[index].hard_type &&
					(!workspace.is_assignable(expected, values[index].type) || (values[index].array_literal && !compatible_value(expected, values[index])))) {
					compatible = false;
					break;
				}
			}
			if (compatible) {
				check_constant_call_arguments(callee, values, nodes, range);
				for (size_t index = 0; index < values.size() && index < signature->arguments.size(); ++index) {
					auto expected = workspace.type_from_name(signature->arguments[index].type, signature_context);
					if (callee.type.symbol_id != "intrinsic:range" && expected.known() && !(expected.kind == TypeKind::Variant && signature->arguments[index].hard_type) && (!values[index].hard_type || (values[index].type.kind == TypeKind::Variant && values[index].constant != ConstantState::Constant)))
						warn("unsafe-call-argument", "Argument requires a more specific type.", nodes[index]->range);
					if (callee.type.symbol_id != "intrinsic:range" && !callee.type.symbol_id.starts_with("builtin:") && callee.type.kind != TypeKind::Builtin) conversion_warnings(expected, values[index], nodes[index]->range);
				}
				auto result_type = workspace.type_from_name(signature->return_type, signature_context);
				// An unavailable return type stays unknown rather than becoming dynamic.
				return call_result(callee, values, std::move(result_type));
			}
		}
		for (auto *signature : arity_matches) {
			bool compatible = true;
			for (size_t index = 0; index < values.size() && index < signature->arguments.size(); ++index) {
				auto expected = workspace.type_from_name(signature->arguments[index].type, signature_context);
				if ((values[index].array_literal && !compatible_value(expected, values[index])) ||
					(expected.known() && values[index].type.known() &&
						!workspace.is_assignable(expected, values[index].type) &&
						!workspace.is_potential_downcast(expected, values[index].type))) {
					compatible = false;
					break;
				}
			}
			if (!compatible) continue;
			for (size_t index = 0; index < values.size() && index < signature->arguments.size(); ++index) {
				auto expected = workspace.type_from_name(signature->arguments[index].type, signature_context);
				if (!workspace.is_potential_downcast(expected, values[index].type) ||
						workspace.warning_policy_.level("unsafe-call-argument", document.resource_path()) == WarningLevel::Ignore) continue;
				warn("unsafe-call-argument", "Argument " + std::to_string(index + 1) + " expects \"" + expected.display() +
					"\", but the value has the broader type \"" + values[index].type.display() + "\".", nodes[index]->range);
			}
			auto result_type = workspace.type_from_name(signature->return_type, signature_context);
			// An unavailable return type stays unknown rather than becoming dynamic.
			return call_result(callee, values, std::move(result_type));
		}
		auto *signature = arity_matches.front();
		for (size_t index = 0; index < values.size() && index < signature->arguments.size(); ++index) {
			auto expected = workspace.type_from_name(signature->arguments[index].type, signature_context);
			if (check_array(expected, values[index], *nodes[index])) continue;
			if (expected.known() && values[index].type.known() && !workspace.is_assignable(expected, values[index].type)) {
				add("argument-type", "Argument " + std::to_string(index + 1) + " expects \"" + expected.display() +
					"\", but received \"" + values[index].type.display() + "\".", nodes[index]->range);
				break;
			}
		}
		auto result_type = workspace.type_from_name(signature->return_type, signature_context);
		return call_result(callee, values, std::move(result_type));
	}

	Value unary_result(const SyntaxNode &node, Value value) {
		const auto &operand = node.children.back();
		if (!value.resolved || !value.type.known()) return {};
		auto op = trim(std::string_view(document.source()).substr(node.start_byte, operand.start_byte - node.start_byte));
		auto finish = [&](Value result) {
			result.constant = value.constant;
			result.suppress_invalid_constant = value.suppress_invalid_constant;
			if (value.constant == ConstantState::Constant) {
				if (auto integer = std::get_if<int64_t>(&value.reduced)) {
					if (op == "-") result.reduced = -*integer;
					else if (op == "+") result.reduced = *integer;
					else if (op == "~") result.reduced = ~*integer;
				} else if (auto number = std::get_if<double>(&value.reduced)) {
					if (op == "-") result.reduced = -*number;
					else if (op == "+") result.reduced = *number;
				} else if (auto boolean = std::get_if<bool>(&value.reduced); boolean && (op == "!" || op == "not")) {
					result.reduced = !*boolean;
				}
			}
			return result;
		};
		if (op == "!" || op == "not") return finish({{TypeKind::Builtin, "bool"}, {}, true, false});
		if (value.type.kind == TypeKind::Variant) return value;
		auto native_op = op;
		if (native_op == "+" || native_op == "-") native_op = "unary" + native_op;
		auto name = value.type.kind == TypeKind::Enum ? "int" : value.type.name;
		if (auto native = workspace.native_api_.find_class(name); native && native->operators_known) {
			for (const auto &entry : native->operators) if (entry.name == native_op && entry.right_type.empty())
				return finish({workspace.type_from_name(entry.return_type, current_class), {}, true, false});
			add("invalid-operator", "Invalid operand for unary operator \"" + native_op + "\".", node.range);
			return {};
		}
		return finish(value);
	}

	Value binary_result(const SyntaxNode &node, Value left_value, Value right_value) {
		auto op = operation(node);
		if (node.kind == "augmented_assignment" && op.ends_with('=')) op.pop_back();
		if (!left_value.resolved || !right_value.resolved || !left_value.type.known() || !right_value.type.known()) return {};
		if ((op == "is" || op == "is not") && left_value.hard_type && left_value.type.kind != TypeKind::Variant &&
				right_value.type.kind != TypeKind::Variant && !workspace.is_assignable(left_value.type, right_value.type) &&
				!workspace.is_assignable(right_value.type, left_value.type))
			add("incompatible-type-test", "Expression cannot have the tested type.", node.range);
		if ((op == "is" || op == "is not") && left_value.hard_type && left_value.type.kind == TypeKind::Builtin &&
				right_value.type.kind == TypeKind::Builtin && left_value.type.name != right_value.type.name &&
				workspace.is_assignable(left_value.type, right_value.type))
			add("incompatible-type-test", "Expression cannot have the tested type.", node.range);
		if (op == "/" && node.kind != "augmented_assignment" && (left_value.type.name == "int" || left_value.type.kind == TypeKind::Enum) &&
				(right_value.type.name == "int" || right_value.type.kind == TypeKind::Enum))
			warn("integer-division", "Integer division. Decimal part will be discarded.", node.range);
		auto finish = [&](Value result) {
			result.hard_type = (left_value.hard_type && right_value.hard_type && left_value.type.kind != TypeKind::Variant && right_value.type.kind != TypeKind::Variant) || (op == "%" && result.type.name == "String");
			result.constant = combined_constant_state({left_value, right_value});
			result.suppress_invalid_constant = left_value.suppress_invalid_constant || right_value.suppress_invalid_constant;
			if (result.constant != ConstantState::Constant) return result;
			if (auto left = std::get_if<std::string>(&left_value.reduced)) {
				if (auto right = std::get_if<std::string>(&right_value.reduced); right && op == "+") {
					result.reduced = *left + *right;
				} else if (op == "%") {
					if (auto formatted = format_constant_string(*left, right_value)) result.reduced = *formatted;
				}
				return result;
			}
			if (auto left = std::get_if<int64_t>(&left_value.reduced)) {
				if (auto right = std::get_if<int64_t>(&right_value.reduced)) {
					if (op == "==") result.reduced = *left == *right;
					else if (op == "!=") result.reduced = *left != *right;
					else if (op == "+") result.reduced = *left + *right;
					else if (op == "-") result.reduced = *left - *right;
					else if (op == "*") result.reduced = *left * *right;
					else if (op == "/" && *right) result.reduced = *left / *right;
					else if (op == "%" && *right) result.reduced = *left % *right;
				}
			} else if (auto left = std::get_if<double>(&left_value.reduced)) {
				if (auto right = std::get_if<double>(&right_value.reduced)) {
					if (op == "+") result.reduced = *left + *right;
					else if (op == "-") result.reduced = *left - *right;
					else if (op == "*") result.reduced = *left * *right;
					else if (op == "/" && *right != 0.0) result.reduced = *left / *right;
				}
			}
			return result;
		};
		if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
			op == "is" || op == "is not" || op == "in" || op == "not in" || op == "and" || op == "or" || op == "&&" || op == "||")
			return finish({{TypeKind::Builtin, "bool"}, {}, true, false});
		if (left_value.type.kind == TypeKind::Variant || right_value.type.kind == TypeKind::Variant)
			return finish({{TypeKind::Variant, "Variant"}, {}, true, false});
		auto left_name = left_value.type.kind == TypeKind::Enum ? "int" : left_value.type.name;
		auto right_name = right_value.type.kind == TypeKind::Enum ? "int" : right_value.type.name;
		if (right_value.type.kind == TypeKind::NativeClass || right_value.type.kind == TypeKind::ScriptClass) right_name = "Object";
		auto *native = workspace.native_api_.find_class(left_name);
		if (native && native->operators_known) {
			const NativeOperator *wildcard = nullptr;
			for (const auto &entry : native->operators) if (entry.name == op) {
				if (entry.right_type == right_name) return finish({workspace.type_from_name(entry.return_type, current_class), {}, true, false});
				if (entry.right_type == "Variant") wildcard = &entry;
			}
			if (wildcard) return finish({workspace.type_from_name(wildcard->return_type, current_class), {}, true, false});
			add("invalid-operator", "Invalid operands \"" + left_value.type.display() + "\" and \"" + right_value.type.display() + "\" for operator \"" + op + "\".", node.range);
			return {};
		}
		// Old reduced snapshots do not contain operator tables. Keep completion-era
		// inference, but do not manufacture incompatibility diagnostics.
		if (left_value.type.name == right_value.type.name) return finish(left_value);
		return {};
	}

	Value apply_attribute_nodes(Value current, const std::vector<const SyntaxNode *> &parts) {
		for (const auto *part_ptr : parts) {
			const auto &part = *part_ptr;
			if (part.kind == "identifier") {
				current = member_value(current, text(document, part), part.range);
			} else if (part.kind == "attribute_call") {
				auto *identifier = first_identifier(part);
				if (!identifier) return {};
				auto receiver = current;
				auto arguments = field(part, "arguments");
				current = call_value(member_value(receiver, text(document, *identifier), identifier->range,
					MemberAccessKind::Method), arguments, part.range);
				if (receiver.type.kind == TypeKind::NativeClass && receiver.type.name == "Engine" &&
						text(document, *identifier) == "get_singleton" && arguments &&
						arguments->children.size() == 1) {
					if (auto singleton_name = string_literal_value(text(document, arguments->children.front()))) {
						if (auto singleton_type = workspace.native_api_.singleton_type(*singleton_name)) {
							current = {{TypeKind::NativeClass, *singleton_type, "native:" + *singleton_type, true}, {}, true, false};
						}
					}
				}
			} else if (part.kind == "attribute_subscript") {
				auto *identifier = first_identifier(part);
				current = identifier ? member_value(current, text(document, *identifier), identifier->range) : Value{};
				if (auto *arguments = field(part, "arguments")) {
					for (const auto &child : arguments->children) require_value(evaluate(child), child.range);
				}
				auto indexed = current;
				if (current.type.name == "Array" && !current.type.arguments.empty()) {
					auto element = current.type.arguments.front();
					current = {element, {}, true, false};
				} else current = {{TypeKind::Variant, "Variant"}, {}, true, false};
				current.native_property_copy = indexed.native_property_copy;
				current.temporary_native_property = indexed.native_property_copy || indexed.temporary_native_property;
				current.immutable = indexed.immutable;
			}
		}
		return current;
	}

	Value apply_attribute_parts(Value current, const SyntaxNode &node, size_t start) {
		std::vector<const SyntaxNode *> parts;
		for (size_t index = start; index < node.children.size(); ++index) parts.push_back(&node.children[index]);
		return apply_attribute_nodes(std::move(current), parts);
	}

	// Arithmetic chains use one heap frame per operator instead of one C++
	// call frame. Suffix repair follows the grammar's existing right-operand
	// rules, and each operand is still evaluated exactly once in source order.
	Value evaluate_operators(const SyntaxNode &root, bool call_target = false,
			bool allow_pseudo_type = false, std::vector<const SyntaxNode *> suffix = {}, bool repair_suffix = false) {
		struct Frame {
			const SyntaxNode *node;
			bool call_target = false;
			bool allow_pseudo_type = false;
			std::vector<const SyntaxNode *> suffix;
			bool repair_suffix = false;
			unsigned stage = 0;
			Value left;
		};
		std::vector<Frame> pending;
		pending.push_back({&root, call_target, allow_pseudo_type, std::move(suffix), repair_suffix, 0, {}});
		Value result;
		while (!pending.empty()) {
			auto &frame = pending.back();
			const auto &node = *frame.node;
			if (frame.repair_suffix && node.kind == "attribute" && !node.children.empty() &&
					(node.children.front().kind == "binary_operator" || node.children.front().kind == "unary_operator")) {
				std::vector<const SyntaxNode *> combined;
				for (size_t index = 1; index < node.children.size(); ++index) combined.push_back(&node.children[index]);
				combined.insert(combined.end(), frame.suffix.begin(), frame.suffix.end());
				frame.suffix = std::move(combined);
				frame.node = &node.children.front();
				continue;
			}
			if (node.kind == "unary_operator" || (!frame.repair_suffix && node.kind == "parenthesized_expression")) {
				if (node.children.empty()) result = {};
				else if (frame.stage == 0) {
					frame.stage = 1;
					auto *operand = node.kind == "unary_operator" ? &node.children.back() : &node.children.front();
					auto child_target = node.kind == "parenthesized_expression" && frame.call_target;
					auto child_pseudo = node.kind == "parenthesized_expression" && frame.allow_pseudo_type;
					pending.push_back({operand, child_target, child_pseudo, std::move(frame.suffix), frame.repair_suffix, 0, {}});
					continue;
				} else if (node.kind == "unary_operator") {
					result = unary_result(node, require_value(std::move(result), node.children.back().range));
				}
				pending.pop_back();
				continue;
			}
			if (node.kind == "binary_operator") {
				auto *left = field(node, "left"), *right = field(node, "right");
				auto op = operation(node);
				if (op == "as" && (!left || !right)) { result = {}; pending.pop_back(); continue; }
				if (frame.stage == 0) {
					frame.stage = 1;
					if (left) { pending.push_back({left, false, false, {}, false, 0, {}}); continue; }
					result = {};
				}
				if (frame.stage == 1) {
					frame.left = left ? require_value(std::move(result), left->range) : Value{};
					if (op == "as") {
						std::string target;
						if (frame.repair_suffix && !frame.suffix.empty())
							target = trim(std::string_view(document.source()).substr(right->start_byte, frame.suffix.back()->end_byte - right->start_byte));
						result = cast_result(node, std::move(frame.left), std::move(target));
						pending.pop_back();
						continue;
					}
					frame.stage = 2;
					if (right && !frame.repair_suffix && (op == "is" || op == "is not"))
						result = constant_value(workspace.type_from_name(text(document, *right), current_class));
					else if (right) {
						pending.push_back({right, false, false, std::move(frame.suffix), frame.repair_suffix, 0, {}});
						continue;
					} else result = {};
				}
				if (right && !frame.repair_suffix && op != "is" && op != "is not") result = require_value(std::move(result), right->range);
				result = binary_result(node, std::move(frame.left), std::move(result));
			} else if (frame.repair_suffix) {
				result = apply_attribute_nodes(evaluate(node, false, !frame.suffix.empty()), frame.suffix);
			} else result = evaluate(node, frame.call_target, frame.allow_pseudo_type);
			pending.pop_back();
		}
		return result;
	}

	Value preload_value(const SyntaxNode *arguments, Range call_range) {
		auto nodes = argument_nodes(arguments);
		if (nodes.size() != 1) {
			add("argument-count", "No callable overload accepts " + std::to_string(nodes.size()) + " argument(s).", call_range);
			Value result;
			result.constant = ConstantState::Runtime;
			return result;
		}
		auto path_value = require_value(evaluate(*nodes.front()), nodes.front()->range);
		auto path = std::get_if<std::string>(&path_value.reduced);
		if (path_value.constant != ConstantState::Constant || !path) {
			add("invalid-preload", "Preloaded path must be a constant string.", nodes.front()->range);
			Value result;
			// Godot still treats a preload with a constant non-String operand as a
			// constant expression, while a runtime path remains nonconstant.
			result.constant = path_value.constant == ConstantState::Constant ?
				ConstantState::Constant : ConstantState::Runtime;
			return result;
		}
		auto normalized = workspace.resolve_path_reference(*path,
			current_class ? current_class->symbol.id : document.resource_path());
		if (!workspace.resource_exists(normalized)) {
			add("missing-preload", "Preload file \"" + normalized + "\" does not exist.", nodes.front()->range);
			return constant_value(ResolvedType::unknown(normalized));
		}
		return constant_value(workspace.type_for_resource_path(normalized, current_class));
	}

	Value evaluate(const SyntaxNode &node, bool call_target = false, bool allow_pseudo_type = false) {
		if (node.kind == "identifier" || node.kind == "name") return resolve_name(text(document, node), node.range.start,
			call_target, node.range, true, allow_pseudo_type);
		if (node.kind == "integer") return constant_value({TypeKind::Builtin, "int"},
			integer_literal_value(text(document, node)).value_or(0));
		if (node.kind == "float") {
			auto value = text(document, node);
			value.erase(std::remove(value.begin(), value.end(), '_'), value.end());
			return constant_value({TypeKind::Builtin, "float"}, std::strtod(value.c_str(), nullptr));
		}
		if (node.kind == "string") return constant_value({TypeKind::Builtin, "String"},
			string_literal_value(text(document, node)).value_or(std::string{}));
		if (node.kind == "string_name") return constant_value({TypeKind::Builtin, "StringName"},
			string_literal_value(text(document, node)).value_or(std::string{}));
		if (node.kind == "node_path") return constant_value({TypeKind::Builtin, "NodePath"},
			string_literal_value(text(document, node)).value_or(std::string{}));
		if (node.kind == "true" || node.kind == "false") return constant_value({TypeKind::Builtin, "bool"}, node.kind == "true");
		if (node.kind == "null") return constant_value({TypeKind::Variant, "Variant"});
		if (node.kind == "get_node") {
			if (static_context) add("static-get-node", "Cannot use get_node shorthand in a static function.", node.range);
			if (current_class && !workspace.is_assignable({TypeKind::NativeClass, "Node", "native:Node"}, {TypeKind::ScriptClass, current_class->symbol.name, current_class->symbol.id}))
				add("non-node-get-node", "Cannot use get_node shorthand on a class that is not a Node.", node.range);
			return {{TypeKind::NativeClass, "Node", "native:Node"}, {}, true, false};
		}
		if (node.kind == "array") {
			Value result{{TypeKind::Builtin, "Array"}, {}, true, false};
			result.array_literal = true;
			for (const auto &child : node.children) if (child.kind != "comment") result.elements.push_back(require_value(evaluate(child), child.range));
			result.constant = combined_constant_state(result.elements);
			result.suppress_invalid_constant = std::any_of(result.elements.begin(), result.elements.end(),
				[](const Value &value) { return value.suppress_invalid_constant; });
			return result;
		}
		if (node.kind == "dictionary") {
			std::vector<Value> values;
			std::vector<ReducedValue> keys;
			std::optional<bool> lua_style;
			for (const auto &child : node.children) {
				if (child.kind == "comment") continue;
				if (child.kind == "pair") {
					auto *key = field(child, "left"), *value = field(child, "value");
					Value key_value;
					if (key) {
						auto separator = value ? std::string_view(document.source()).substr(key->end_byte, value->start_byte - key->end_byte) : std::string_view{};
						bool lua = separator.find('=') != std::string_view::npos;
						if (lua_style && *lua_style != lua) add("dictionary-style", "Mixing dictionary styles is not allowed.", key->range);
						lua_style = lua;
						key_value = separator.find('=') != std::string_view::npos && key->kind == "identifier" ?
							constant_value({TypeKind::Builtin, "String"}, text(document, *key)) : require_value(evaluate(*key), key->range);
						if (key_value.reduced.index() != 0 && std::find(keys.begin(), keys.end(), key_value.reduced) != keys.end())
							add("duplicate-key", "Key was already used in this dictionary.", key->range);
						keys.push_back(key_value.reduced);
					}
					values.push_back(key_value);
					if (value) values.push_back(require_value(evaluate(*value), value->range));
				} else values.push_back(evaluate(child));
			}
			Value result{{TypeKind::Builtin, "Dictionary"}, {}, true, false};
			result.dictionary_literal = true;
			result.elements = values;
			result.constant = combined_constant_state(values);
			result.suppress_invalid_constant = std::any_of(values.begin(), values.end(),
				[](const Value &value) { return value.suppress_invalid_constant; });
			return result;
		}
		if (node.kind == "pair") {
			std::vector<Value> values;
			for (const auto &child : node.children) values.push_back(require_value(evaluate(child), child.range));
			Value result{{TypeKind::Variant, "Variant"}, {}, true, false};
			result.constant = combined_constant_state(values);
			result.suppress_invalid_constant = std::any_of(values.begin(), values.end(),
				[](const Value &value) { return value.suppress_invalid_constant; });
			return result;
		}
		if (node.kind == "parenthesized_expression" || node.kind == "unary_operator" || node.kind == "binary_operator")
			return evaluate_operators(node, call_target, allow_pseudo_type);
		if (node.kind == "await_expression") {
			if (node.children.empty()) return {};
			auto operand = evaluate(node.children.front());
			if (operand.untyped_script_callable && is_call(node.children.front())) {
				// A return type inferred from the body does not constrain await.
				auto *owner = workspace.find_class(operand.callable_context_id);
				auto inherited = owner ? inherited_return_constraint(*operand.untyped_script_callable, *owner) : ResolvedType{};
				operand.type = inherited.known() ? std::move(inherited) : ResolvedType{TypeKind::Variant, "Variant"};
				operand.untyped_script_callable = nullptr;
			}
			if ((!operand.coroutine || !is_call(node.children.front())) && operand.type.kind != TypeKind::Signal &&
				((operand.hard_type && operand.type.kind != TypeKind::Variant) || operand.constant == ConstantState::Constant))
				warn("redundant-await", "Await is unnecessary because the expression is not a coroutine or signal.", node.range);
			operand.coroutine = false;
			if (operand.type.kind != TypeKind::Signal) return operand;
			auto result = Value{awaited_type(operand.type), {}, operand.resolved, false};
			result.hard_type = !operand.type.signal_arguments.empty();
			return result;
		}
		if (node.kind == "conditional_expression") {
			auto condition = field(node, "condition") ? require_value(evaluate(*field(node, "condition")), field(node, "condition")->range) : Value{};
			auto left = field(node, "left") ? evaluate(*field(node, "left")) : Value{};
			auto right = field(node, "right") ? evaluate(*field(node, "right")) : Value{};
			auto aligned = left.type.known() && right.type.known() && left.type.kind == right.type.kind &&
				left.type.name == right.type.name && left.type.instance == right.type.instance &&
				(left.type.symbol_id.empty() || right.type.symbol_id.empty() || left.type.symbol_id == right.type.symbol_id);
			Value result = aligned ? left : Value{{TypeKind::Variant, "Variant"}, {}, true, false};
			result.hard_type = left.hard_type && right.hard_type;
			if (left.type.known() && right.type.known() && left.type.kind != TypeKind::Variant && right.type.kind != TypeKind::Variant &&
				!workspace.is_assignable(left.type, right.type) && !workspace.is_assignable(right.type, left.type))
				warn("incompatible-ternary", "Values of the ternary expression have incompatible types.", node.range);
			result.constant = combined_constant_state({condition, left, right});
			result.suppress_invalid_constant = condition.suppress_invalid_constant ||
				left.suppress_invalid_constant || right.suppress_invalid_constant;
			return result;
		}
		if (node.kind == "assignment" || node.kind == "augmented_assignment") {
			auto left = field(node, "left"), right = field(node, "right");
			Value target;
			if (left) {
				if (left->kind == "identifier") target = resolve_name(text(document, *left), left->range.start, false, left->range, false);
				else target = evaluate(*left);
				if (target.binding) {
					if (target.binding->function_depth < functions.size())
						warn("confusable-capture-reassignment", "Reassigning a captured value does not change the outer variable.", left->range);
					if (node.kind == "augmented_assignment" && !target.binding->assigned) {
						std::erase_if(diagnostics, [&](const Diagnostic &d) { return d.code == "unassigned-variable" && d.range.start == left->range.start; });
						warn("unassigned-variable-op-assign", "Variable is used in an assignment operator before being assigned.", left->range);
					}
					target.binding->written = true;
					target.binding->assigned = true;
				}
				if (target.temporary_native_property && workspace.target_version_ >= GodotVersion{4, 7, 0}) warn("confusable-temporary-modification", "This modifies a temporary copy of a native property.", left->range);
				if (target.immutable && (target.hard_type || target.type.kind == TypeKind::Callable)) add("constant-assignment", "Cannot assign a new value to a constant.", left->range);
			}
			auto value = right ? require_value(evaluate(*right), right->range) : Value{};
			if (node.kind == "augmented_assignment") value = binary_result(node, target, std::move(value));
			bool indexed = left && (left->kind == "subscript" || (left->kind == "attribute" && !left->children.empty() && left->children.back().kind == "attribute_subscript"));
			if (right && target.hard_type) conversion_warnings(target.type, value, node.range);
			if (right && target.hard_type && !check_array(target.type, value, *right) && !compatible_value(target.type, value)) {
				add("type-mismatch", indexed ? "Assigned value is incompatible with the array element type." :
					"Cannot assign a value of type \"" + value.type.display() + "\" to \"" + target.type.display() + "\".", right->range);
			}
			return value;
		}
		if (node.kind == "subscript") {
			auto base = node.children.empty() ? Value{} : evaluate(node.children.front(), false, true);
			std::vector<Value> parts{base};
			if (auto *arguments = field(node, "arguments")) for (const auto &child : arguments->children) {
				auto index = require_value(evaluate(child), child.range);
				if (base.type.name == "Array" && index.type.known() && index.type.kind != TypeKind::Variant && index.type.name != "int" && index.type.name != "float" && index.type.kind != TypeKind::Enum)
					add("invalid-index", "Array indices must be integers.", child.range);
				parts.push_back(index);
			}
			Value result;
			if (base.type.kind == TypeKind::Builtin && base.type.name == "Array" && !base.type.arguments.empty()) {
				result = {base.type.arguments.front(), {}, true, false};
			} else if (base.type.kind == TypeKind::Builtin && base.type.name == "String") {
				result = {{TypeKind::Builtin, "String"}, {}, true, false};
			} else {
				result = {{TypeKind::Variant, "Variant"}, {}, true, false};
			}
			result.constant = combined_constant_state(parts);
			result.immutable = base.immutable;
			result.native_property_copy = base.native_property_copy;
			result.temporary_native_property = base.native_property_copy || base.temporary_native_property;
			if (base.array_literal && parts.size() == 2) {
				if (auto index = std::get_if<int64_t>(&parts[1].reduced); index && *index >= 0 && static_cast<size_t>(*index) < base.elements.size()) {
					auto element = base.elements[*index];
					element.immutable = base.immutable;
					return element;
				}
			}
			return result;
		}
		if (node.kind == "call") {
			const SyntaxNode *callee_node = nullptr;
			for (const auto &child : node.children) if (child.field != "arguments") { callee_node = &child; break; }
			if (callee_node && callee_node->kind == "identifier" && text(document, *callee_node) == "yield") return {};
			if (callee_node && callee_node->kind == "identifier" && text(document, *callee_node) == "preload") {
				return preload_value(field(node, "arguments"), node.range);
			}
			auto callee = callee_node ? evaluate(*callee_node, callee_node->kind == "identifier", true) : Value{};
			if (callee_node && text(document, *callee_node).starts_with("super") && current_class) {
				if (auto *base = workspace.find_class(current_class->base_class_id)) {
					auto name = text(document, *callee_node) == "super" ? current_function : text(document, *callee_node).substr(6);
					if (auto *method = workspace.find_member(*base, name); method && method->is_abstract) add("abstract-call", "Cannot call an abstract superclass implementation.", node.range);
				}
			}
			auto result = call_value(std::move(callee), field(node, "arguments"), node.range);
			if (callee_node && callee_node->kind == "identifier" && text(document, *callee_node) == "load") {
				auto nodes = argument_nodes(field(node, "arguments"));
				if (nodes.size() == 1) if (auto path = string_literal_value(text(document, *nodes.front()))) {
					auto loaded = Value{workspace.type_for_resource_path(*path, current_class), {}, true, false};
					loaded.constant = ConstantState::Runtime;
					return loaded;
				}
			}
			return result;
		}
		if (node.kind == "base_call") {
			auto *identifier = first_identifier(node);
			Value callee;
			if (identifier && current_class && !current_class->base_class_id.empty()) {
				Value base;
				if (current_class->base_class_id.starts_with("native:")) base = {{TypeKind::NativeClass,
					current_class->base_class_id.substr(7), current_class->base_class_id, true}, {}, true, false};
				else if (auto *record = workspace.find_class(current_class->base_class_id)) base = {{TypeKind::ScriptClass,
					record->symbol.name, record->symbol.id, true}, {}, true, false};
				callee = member_value(base, text(document, *identifier), identifier->range, MemberAccessKind::Method);
				if (auto *record = workspace.find_class(current_class->base_class_id))
					if (auto *method = workspace.find_member(*record, text(document, *identifier)); method && method->is_abstract) add("abstract-call", "Cannot call an abstract superclass implementation.", node.range);
			}
			return call_value(std::move(callee), field(node, "arguments"), node.range);
		}
		if (node.kind == "attribute") {
			if (node.children.empty()) return {};
			if (uses_godot_4_8_rules() && node.children.size() > 1) {
				auto *receiver = unwrapped_expression(&node.children.front());
				const auto &member = node.children[1];
				auto *name = member.kind == "attribute_call" ? first_identifier(member) : nullptr;
				if (receiver && receiver->kind == "identifier" && text(document, *receiver) == "self" &&
						name && text(document, *name) == "free")
					add("free-self", "Calling \"self.free()\" can lead to bugs and crashes. Consider using \"queue_free()\" instead.",
							{node.range.start, member.range.end});
			}
			if ((node.children.front().kind == "binary_operator" || node.children.front().kind == "unary_operator") && node.children.size() > 1) {
				std::vector<const SyntaxNode *> suffix;
				for (size_t index = 1; index < node.children.size(); ++index) suffix.push_back(&node.children[index]);
				return evaluate_operators(node.children.front(), false, false, std::move(suffix), true);
			}
			return apply_attribute_parts(evaluate(node.children.front(), false, true), node, 1);
		}
		if (node.kind == "lambda") {
			analyze_lambda(node);
			Value result{{TypeKind::Callable, "Callable"}, {syntax_signature(node)}, true, true};
			if (current_class) result.callable_context_id = current_class->symbol.id;
			return result;
		}
		if (node.kind == "annotation" || node.kind == "annotations" || node.kind == "comment" || node.kind == "type") return {};
		Value last;
		for (const auto &child : node.children) last = evaluate(child);
		return last;
	}

	const Symbol *function_symbol(const SyntaxNode &node) const {
		if (!current_class) return nullptr;
		auto *name_node = field(node, "name");
		auto name = name_node ? text(document, *name_node) : (node.kind == "constructor_definition" ? "_init" : "");
		for (const auto &member : current_class->members) {
			if (member.name == name && member.range.start == node.range.start) return &member;
		}
		return nullptr;
	}

	void bind_parameters(const SyntaxNode *parameters, const Symbol *function) {
		if (!parameters) return;
		for (const auto &parameter : parameters->children) {
			auto *identifier = first_identifier(parameter);
			if (!identifier) continue;
			if (!field(parameter, "type") && !parameter.has_error)
				warn_untyped_declaration("Parameter", document.text(*identifier), parameter.range);
			if (auto *value = field(parameter, "value")) {
				auto initial = require_value(evaluate(*value), value->range);
				if (auto *type = field(parameter, "type"); type && inferred_annotation(text(document, *type)) && initial.resolved && !initial.hard_type)
					add("inference-failed", "Cannot infer parameter type from a weak value.", parameter.range);
			}
			if (parameter.kind == "variadic_parameter") {
				if (auto *type = field(parameter, "type"); type && text(document, *type) != "Array") add("variadic-type", "The rest parameter type must be Array.", parameter.range);
			}
			ResolvedType type{TypeKind::Variant, "Variant"};
			if (function) for (const auto &child : function->children) {
				if (child.is_parameter && child.name == text(document, *identifier)) {
					if (child.is_inferred) {
						std::vector<std::string> stack;
						type = workspace.type_of_symbol(child, document, child.range.start, stack);
					} else {
						type = workspace.type_from_name(child.declared_type, current_class);
					}
					if (!type.known()) type = {TypeKind::Variant, "Variant"};
					break;
				}
			} else if (auto *type_node = field(parameter, "type"); type_node && !inferred_annotation(text(document, *type_node))) {
				type = workspace.type_from_name(text(document, *type_node), current_class);
				if (!type.known()) {
					auto declared = text(document, *type_node);
					if (auto message = workspace.invalid_type_message(declared, current_class)) {
						add("invalid-type", *message, type_node->range);
					} else {
						add("unknown-type", "Could not find type \"" + declared + "\" in the current scope.",
							type_node->range);
					}
					type = {TypeKind::Variant, "Variant"};
				}
			}
			declare(*identifier, {type, {}, true, false}, "unused-parameter");
			if (auto &binding = scopes.back()[text(document, *identifier)]; binding.type.kind == TypeKind::Variant && field(parameter, "value")) {
				auto initial = evaluate(*field(parameter, "value"));
				if (!field(parameter, "type") && initial.type.kind != TypeKind::Variant) { binding.type = initial.type; binding.hard_type = false; }
			}
		}
	}

	void analyze_function(const SyntaxNode &node) {
		auto *saved_class = current_class;
		auto saved_static = static_context;
		auto saved_function = current_function;
		current_class = document.class_at(node.range.start);
		auto *function = function_symbol(node);
		static_context = function && function->is_static;
		current_function = function ? function->name : "";
		auto *body = field(node, "body");
		if (function && !field(node, "return_type") && !node.has_error)
			warn_untyped_declaration("Function", function->name, function->selection_range);
		if (!body) { current_class = saved_class; static_context = saved_static; current_function = saved_function; return; }
		scopes.emplace_back();
		if (node.has_error || body->has_error) for (auto &frame : functions) frame.damaged = true;
		functions.push_back({{}, node.has_error || body->has_error});
		bind_parameters(field(node, "parameters"), function);
		auto expected = function && !function->declared_type.empty() ? workspace.type_from_name(function->declared_type, current_class) : ResolvedType{};
		if (function && function->declared_type.empty() && workspace.target_version_ >= GodotVersion{4, 7, 0} && current_class)
			expected = inherited_return_constraint(*function, *current_class);
		analyze_block(*body, expected);
		if (function && !body->has_error && expected.known() && expected.kind != TypeKind::Void && !always_returns(*body)) {
			add("missing-return-path", "Not all code paths return a value of type \"" + expected.display() + "\".", function->selection_range);
		}
		finish_function();
		scopes.pop_back();
		current_class = saved_class;
		static_context = saved_static;
		current_function = saved_function;
	}

	void analyze_lambda(const SyntaxNode &node) {
		auto *body = field(node, "body");
		if (!body) return;
		if (!field(node, "return_type") && !node.has_error) {
			auto *name = field(node, "name");
			warn_untyped_declaration("Function", name ? document.text(*name) : "<anonymous lambda>",
					name ? name->range : node.range);
		}
		scopes.emplace_back();
		if (node.has_error || body->has_error) for (auto &frame : functions) frame.damaged = true;
		functions.push_back({{}, node.has_error || body->has_error});
		bind_parameters(field(node, "parameters"), nullptr);
		ResolvedType expected;
		if (auto *type = field(node, "return_type")) expected = workspace.type_from_name(text(document, *type), current_class);
		analyze_block(*body, expected);
		if (!body->has_error && expected.known() && expected.kind != TypeKind::Void && !always_returns(*body)) {
			add("missing-return-path", "Not all lambda code paths return a value of type \"" + expected.display() + "\".", node.range);
		}
		finish_function();
		scopes.pop_back();
	}

	void analyze_accessor(const SyntaxNode &node, const ResolvedType &expected, const ResolvedType &property_type = {}) {
		auto *body = field(node, "body");
		if (!body) return;
		scopes.emplace_back();
		if (node.has_error || body->has_error) for (auto &frame : functions) frame.damaged = true;
		functions.push_back({{}, node.has_error || body->has_error});
		bind_parameters(child_kind(node, "parameters"), nullptr);
		if (node.kind == "set_body") for (auto &[name, value] : scopes.back()) {
			(void)name;
			if (property_type.known()) value.type = property_type;
			if (value.binding) value.binding->read = true;
		}
		analyze_block(*body, expected);
		if (!body->has_error && expected.known() && expected.kind != TypeKind::Void && !always_returns(*body)) {
			add("missing-return-path", "Not all accessor code paths return a value of type \"" + expected.display() + "\".", node.range);
		}
		finish_function();
		scopes.pop_back();
	}

	void bind_local(const SyntaxNode &node, Value initializer) {
		if (scopes.empty()) return;
		auto *name_node = field(node, "name");
		if (!name_node) return;
		ResolvedType type{TypeKind::Variant, "Variant"};
		if (auto *type_node = field(node, "type")) {
			auto declared = text(document, *type_node);
			if (inferred_annotation(declared)) {
				type = initializer.type;
			} else {
				type = resolve_type_name(declared);
			}
		} else if (node.kind == "const_statement" && initializer.type.known()) {
			type = initializer.type;
		} else if (initializer.type.known()) {
			type = initializer.type;
		}
		if (node.kind == "const_statement" && type.name == "GDScript" && initializer.type.kind == TypeKind::ScriptClass) type = initializer.type;
		Value binding{type, {}, type.known(), false};
		binding.hard_type = field(node, "type") || node.kind == "const_statement" || type.kind == TypeKind::Callable || type.kind == TypeKind::Signal;
		binding.callable = initializer.callable;
		binding.signatures = initializer.signatures;
		binding.coroutine = initializer.coroutine;
		if (binding.callable) binding.untyped_script_callable = initializer.untyped_script_callable;
		binding.callable_context_id = initializer.callable_context_id;
		if (node.kind == "const_statement") {
			binding.immutable = true;
			binding.constant = initializer.constant;
			binding.reduced = initializer.reduced;
			binding.elements = initializer.elements;
			binding.array_literal = initializer.array_literal;
			binding.dictionary_literal = initializer.dictionary_literal;
			binding.enum_namespace = initializer.enum_namespace;
			binding.suppress_invalid_constant = initializer.suppress_invalid_constant;
		} else {
			binding.constant = ConstantState::Runtime;
		}
		declare(*name_node, std::move(binding), node.kind == "const_statement" ? "unused-local-constant" : "unused-variable");
		if (auto &bound = scopes.back()[text(document, *name_node)]; bound.binding) {
			bound.binding->assigned = field(node, "value") != nullptr;
			bound.binding->default_initialized = field(node, "type") && type.kind != TypeKind::Variant;
		}
	}

	ResolvedType resolve_type_name(std::string name) {
		auto dot = name.find('.');
		auto root = name.substr(0, dot);
		for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) if (auto found = scope->find(root); found != scope->end() && found->second.immutable) {
			auto value = found->second;
			if (value.binding) value.binding->read = true;
			while (dot != std::string::npos) {
				auto next = name.find('.', dot + 1);
				value = member_value(value, name.substr(dot + 1, next - dot - 1), {});
				dot = next;
			}
			if (value.type.kind == TypeKind::ScriptClass || value.type.kind == TypeKind::NativeClass) value.type.instance = true;
			if (value.type.kind == TypeKind::Enum && !value.enum_namespace) return ResolvedType::unknown(name);
			return value.type;
		}
		return workspace.type_from_name(std::move(name), current_class);
	}

	bool enum_has_value(const ResolvedType &type, int64_t number) const {
		for (const auto &[id, record] : workspace.classes_) for (const auto &member : record->members) {
			(void)id;
			if (member.kind != SymbolKind::Enum || member.id != type.symbol_id) continue;
			for (const auto &value : member.children) {
				auto integer = integer_literal_value(value.initializer);
				if (!integer || *integer == number) return true;
			}
			return false;
		}
		return true;
	}

	void conversion_warnings(const ResolvedType &expected, const Value &value, Range range) {
		if (expected.name == "int" && value.type.name == "float")
			warn("narrowing-conversion", "Narrowing conversion from float to int.", range);
		if (expected.kind == TypeKind::Enum && value.type.kind == TypeKind::Builtin && value.type.name == "int")
			warn("int-as-enum-without-cast", "Integer used as enum without an explicit cast.", range);
	}

	void check_declared_assignment(const SyntaxNode &node, const Value &initializer) {
		auto *type_node = field(node, "type");
		if (!type_node) return;
		auto declared = text(document, *type_node);
		if (declared.empty()) return;
		if (inferred_annotation(declared)) {
			if (field(node, "value") && initializer.resolved && !initializer.hard_type)
				add("inference-failed", "Cannot infer a static type from this value.", node.range);
			else if (initializer.type.kind == TypeKind::Variant && initializer.constant != ConstantState::Constant)
				warn("inference-on-variant", "The inferred variable has type Variant.", node.range);
			return;
		}
		auto expected = resolve_type_name(declared);
		if (!expected.known() && !workspace.type_from_name(declared, current_class).known()) {
			auto root = declared.substr(0, declared.find('.'));
			for (const auto &scope : scopes) if (scope.contains(root) && scope.at(root).immutable) {
				add("invalid-type", "Constant does not contain a type.", node.range);
				break;
			}
		}
		if (field(node, "value")) conversion_warnings(expected, initializer, node.range);
		if (auto value = field(node, "value"); value && check_array(expected, initializer, *value)) return;
		if (expected.kind == TypeKind::Enum && !field(node, "value") && !enum_has_value(expected, 0)) warn("enum-variable-without-default", "Enum has no zero value; provide an initializer.", node.range);
		if (expected.kind == TypeKind::Void) return;
		if (!expected.known() || !initializer.type.known() || initializer.type.kind == TypeKind::Variant) return;
		if (workspace.is_potential_downcast(expected, initializer.type)) {
			return;
		} else if (!workspace.is_assignable(expected, initializer.type)) {
			add("type-mismatch", "Cannot assign a value of type \"" + initializer.type.display() +
				"\" to \"" + declared + "\".", node.range);
		}
	}

	void annotation_reads(const SyntaxNode &root) {
		std::vector<const SyntaxNode *> pending{&root};
		while (!pending.empty()) {
			const auto &node = *pending.back();
			pending.pop_back();
			if (node.kind == "identifier") {
				for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
					auto found = scope->find(text(document, node));
					if (found != scope->end()) { if (found->second.binding) found->second.binding->read = true; break; }
				}
			}
			for (auto child = node.children.rbegin(); child != node.children.rend(); ++child)
				if (node.kind != "annotation" || child->field == "arguments") pending.push_back(&*child);
		}
	}

	void analyze_block(const SyntaxNode &block, const ResolvedType &expected_return) {
		pending_locals.emplace_back();
		active_blocks.push_back(block.range);
		for (const auto &statement : block.children) if (statement.kind == "variable_statement" || statement.kind == "const_statement")
			if (auto *name = field(statement, "name")) pending_locals.back()[text(document, *name)] = name->range.start;
		unsigned flow = FallsThrough;
		bool reported = false;
		for (const auto &statement : block.children) {
			if (statement.kind == "comment") continue;
			if (statement.kind == "annotation") { annotation_reads(statement); continue; }
			if (!(flow & FallsThrough) && !reported && !block.has_error && (functions.empty() || !functions.back().damaged)) {
				warn("unreachable-code", "This statement cannot be reached.", statement.range);
				reported = true;
			}
			analyze_statement(statement, expected_return);
			if (flow & FallsThrough) flow = (flow & ~FallsThrough) | statement_flow(statement, document);
		}
		pending_locals.pop_back();
		active_blocks.pop_back();
	}

	void analyze_scoped_body(const SyntaxNode *body, const ResolvedType &expected_return,
		std::optional<std::pair<std::string, Value>> binding = std::nullopt) {
		if (!body) return;
		scopes.emplace_back();
		if (binding) scopes.back()[binding->first] = binding->second;
		analyze_block(*body, expected_return);
		scopes.pop_back();
	}

	bool is_call(const SyntaxNode &node) const {
		if (node.kind == "call" || node.kind == "base_call") return true;
		if ((node.kind == "parenthesized_expression" || node.kind == "await_expression") && !node.children.empty()) return is_call(node.children.front());
		return node.kind == "attribute" && !node.children.empty() && node.children.back().kind == "attribute_call";
	}

	const SyntaxNode *unwrapped_expression(const SyntaxNode *node) const {
		while (node && node->kind == "parenthesized_expression" && !node->children.empty()) node = &node->children.front();
		return node;
	}

	bool has_statement_effect(const SyntaxNode &node) const {
		auto *expression = unwrapped_expression(&node);
		if (!expression) return true;
		return expression->kind == "assignment" || expression->kind == "augmented_assignment" ||
			expression->kind == "await_expression" || is_call(*expression);
	}

	void analyze_statement(const SyntaxNode &node, const ResolvedType &expected_return) {
		for (const auto &child : node.children) if (child.kind == "annotations") annotation_reads(child);
		if (node.kind == "variable_statement" || node.kind == "const_statement" ||
			node.kind == "export_variable_statement" || node.kind == "onready_variable_statement") {
			if (node.has_error) return;
			warn_untyped_variable(node);
			Value initializer;
			if (auto *value = field(node, "value")) initializer = require_value(evaluate(*value), value->range);
			check_declared_assignment(node, initializer);
			if (node.kind == "const_statement" && initializer.constant == ConstantState::Runtime &&
					!initializer.suppress_invalid_constant) {
				if (auto *value = field(node, "value")) report_invalid_constant(node, *value);
			}
			bind_local(node, initializer);
			return;
		}
		if (node.kind == "expression_statement") {
			if (node.has_error) return;
			if (trim(document.text(node)) == "void") return; // Rejected by the structural parser checks.
			if (!uses_godot_4_8_rules() && node.children.size() == 1 && node.children.front().kind == "string") return;
			for (const auto &child : node.children) {
				auto value = evaluate(child);
				if (value.coroutine && child.kind != "await_expression") warn("missing-await", "Coroutine call should be awaited.", child.range);
				if (child.kind == "call" && value.type.known() && value.type.kind != TypeKind::Void && value.type.kind != TypeKind::Variant) {
					auto *callee = first_identifier(child);
					if (callee && (text(document, *callee) == "preload" || (value.explicit_return_type && current_class && workspace.find_member(*current_class, text(document, *callee)))))
						warn("return-value-discarded", "The function returns a value that will be discarded.", child.range);
				}
			}
			const SyntaxNode *expression = nullptr;
			for (const auto &child : node.children) if (child.kind != "comment") { expression = &child; break; }
			if (expression && !has_statement_effect(*expression)) {
				auto *unwrapped = unwrapped_expression(expression);
				if (unwrapped && unwrapped->kind == "conditional_expression") {
					warn("standalone-ternary", "Standalone ternary operator (the return value is being discarded).", expression->range);
				} else {
					warn("standalone-expression", "Standalone expression (the line may have no effect).", expression->range);
				}
			}
			return;
		}
		if (node.kind == "return_statement") {
			if (node.has_error) return;
			const SyntaxNode *value_node = node.children.empty() ? nullptr : &node.children.front();
			if (!expected_return.known()) { if (value_node) evaluate(*value_node); return; }
			if (expected_return.kind == TypeKind::Void && value_node) {
				auto value = evaluate(*value_node);
				if (value.resolved && value.type.kind != TypeKind::Void && is_call(*value_node) && !value.explicit_return_type) {
					warn("unsafe-void-return", "The returned call is not guaranteed to return void.", node.range);
				} else if (value.resolved && value.type.kind == TypeKind::Variant && is_call(*value_node)) {
					// An explicitly Variant-returning call is allowed here by Godot.
				} else if (value.resolved && value.type.known() && value.type.kind != TypeKind::Void)
					add("return-value-in-void", "A void function cannot return a value.", node.range);
			} else if (expected_return.kind != TypeKind::Void && !value_node && !nullable_return_type(expected_return)) {
				add("missing-return-value", "A value of type \"" + expected_return.display() + "\" must be returned.", node.range);
			} else if (value_node) {
				auto value = require_value(evaluate(*value_node), value_node->range);
				conversion_warnings(expected_return, value, node.range);
				if (check_array(expected_return, value, *value_node)) return;
				auto actual = value.type;
				if (actual.known() && actual.kind != TypeKind::Variant && workspace.is_potential_downcast(expected_return, actual)) {
					return;
				} else if (actual.known() && ((actual.kind == TypeKind::Variant && value.constant == ConstantState::Constant && !nullable_return_type(expected_return)) || (actual.kind != TypeKind::Variant && !workspace.is_assignable(expected_return, actual)))) {
					add("return-type-mismatch", "Cannot return \"" + actual.display() + "\" from a function returning \"" +
						expected_return.display() + "\".", value_node->range);
				}
			}
			return;
		}
		if (node.kind == "if_statement") {
			if (auto *condition = field(node, "condition")) require_value(evaluate(*condition), condition->range);
			analyze_scoped_body(field(node, "body"), expected_return);
			for (const auto &alternative : node.children) if (alternative.field == "alternative") {
				if (auto *condition = field(alternative, "condition")) require_value(evaluate(*condition), condition->range);
				analyze_scoped_body(field(alternative, "body"), expected_return);
			}
			return;
		}
		if (node.kind == "for_statement") {
			auto *right = field(node, "right");
			auto iterable = right ? evaluate(*right) : Value{};
			auto *left = field(node, "left");
			Value binding{{TypeKind::Variant, "Variant"}, {}, true, false};
			binding.hard_type = iterable.hard_type;
			if (iterable.type.name == "bool") add("not-iterable", "Unable to iterate on value of type bool.", node.range);
			else if (iterable.type.name == "int" || iterable.type.name == "float" || iterable.type.name == "String") binding.type = iterable.type;
			else if (iterable.type.kind == TypeKind::Enum && !iterable.type.symbol_id.ends_with("::<anonymous>")) binding.type = {TypeKind::Builtin, "int"};
			else if (iterable.type.kind == TypeKind::Enum) binding.type = {TypeKind::Builtin, "int"};
			else if (!iterable.type.arguments.empty()) binding.type = iterable.type.arguments.front();
			else if (iterable.type.kind == TypeKind::ScriptClass) {
				if (auto *record = workspace.find_class(iterable.type.symbol_id)) if (auto *method = workspace.find_member(*record, "_iter_get"))
					binding.type = workspace.type_from_name(script_signature(*method).return_type, record);
			}
			if (right && right->kind == "call") if (auto *callee = first_identifier(*right); callee && text(document, *callee) == "range") binding.type = {TypeKind::Builtin, "int"};
			if (auto *type = field(node, "type")) {
				auto expected = resolve_type_name(text(document, *type));
				if (binding.type.kind != TypeKind::Variant && !workspace.is_assignable(expected, binding.type) && !workspace.is_potential_downcast(expected, binding.type))
					add("iteration-type", "Iterator value is incompatible with the specified type.", node.range);
				if (iterable.array_literal) for (const auto &element : iterable.elements)
					if (!compatible_value(expected, element)) { add("iteration-type", "Array element is incompatible with the iterator type.", node.range); break; }
				if (iterable.type.name == "Dictionary" && right) for (const auto &pair : right->children) if (auto *key = field(pair, "left"))
					if (!compatible_value(expected, text(document, pair).find('=') != std::string::npos && key->kind == "identifier" ? constant_value({TypeKind::Builtin, "String"}, text(document, *key)) : evaluate(*key))) { add("iteration-type", "Dictionary key is incompatible with the iterator type.", node.range); break; }
				binding.type = expected;
				binding.hard_type = true;
			} else if (left && (binding.type.kind == TypeKind::Variant || !binding.hard_type) && !node.has_error) {
				warn_untyped_declaration("Iterator variable", document.text(*left), left->range);
			}
			analyze_scoped_body(field(node, "body"), expected_return,
				left ? std::optional(std::pair{text(document, *left), binding}) : std::nullopt);
			return;
		}
		if (node.kind == "while_statement") {
			if (auto *condition = field(node, "condition")) require_value(evaluate(*condition), condition->range);
			analyze_scoped_body(field(node, "body"), expected_return);
			return;
		}
		if (node.kind == "match_statement") {
			if (auto *value = field(node, "value")) evaluate(*value);
			auto *match_body = field(node, "body");
			bool covered = false;
			if (match_body) for (const auto &section : match_body->children) if (section.kind == "pattern_section") {
				if (covered && !match_body->has_error && (functions.empty() || !functions.back().damaged))
					warn("unreachable-pattern", "This pattern cannot be reached after a catch-all pattern.",
						{section.range.start, field(section, "body") ? field(section, "body")->range.start : section.range.end});
				covered |= catch_all_pattern(section, document);
				scopes.emplace_back();
				std::function<void(const SyntaxNode &)> bind_patterns = [&](const SyntaxNode &pattern) {
					if (pattern.kind == "pattern_binding") {
						if (auto *identifier = first_identifier(pattern)) declare(*identifier, {{TypeKind::Variant, "Variant"}, {}, true, false}, "unused-variable");
						return;
					}
					for (const auto &child : pattern.children) bind_patterns(child);
				};
				bind_patterns(section);
				for (const auto &pattern : section.children) if (pattern.field != "body" && pattern.kind != "pattern_guard") {
					std::function<void(const SyntaxNode &)> inspect = [&](const SyntaxNode &part) {
						if (part.kind == "pattern_binding" || part.kind == "comment" || text(document, part) == "_") return;
						if (part.kind == "identifier" || part.kind == "attribute") { evaluate(part); return; }
						if (part.kind == "subscript" || part.kind == "call" || part.kind == "binary_operator") {
							auto value = evaluate(part);
							if (value.constant != ConstantState::Constant) {
								auto range = part.range;
								if (part.kind == "subscript") { range.start = range.end = document.syntax_root().range.end; ++range.start.line; ++range.end.line; }
								add("invalid-match-pattern", "Match pattern must be a constant expression, identifier, or attribute access.", range);
							}
							return;
						}
						for (const auto &child : part.children) inspect(child);
					};
					inspect(pattern);
				}
				if (auto *guard = child_kind(section, "pattern_guard")) for (const auto &child : guard->children) evaluate(child);
				if (auto *body = field(section, "body")) analyze_block(*body, expected_return);
				scopes.pop_back();
			}
			return;
		}
		if (node.kind == "function_definition" || node.kind == "constructor_definition") {
			analyze_function(node);
			return;
		}
		for (const auto &child : node.children) analyze_statement(child, expected_return);
	}

	bool always_returns(const SyntaxNode &node) const {
		return statement_flow(node, document) == Returns;
	}

	bool subtype(const ResolvedType &target, const ResolvedType &source) const {
		if (target.kind == TypeKind::Variant) return true;
		if (source.kind == TypeKind::Variant) return false;
		if (target.kind == TypeKind::Builtin || source.kind == TypeKind::Builtin)
			return target.kind == source.kind && target.display() == source.display();
		return workspace.is_assignable(target, source);
	}

	void validate_classes() {
		for (const auto &record : document.classes()) {
			auto *base = workspace.find_class(record.base_class_id);
			auto native_base = workspace.native_base(record);
			if (workspace.native_api_.is_builtin_class(record.symbol.name)) add("builtin-shadow", "Class hides a built-in type.", record.symbol.selection_range);
			if (record.base_class_id.starts_with("native:") && workspace.native_api_.singleton_type(record.base_class_id.substr(7)))
				{
					auto range = record.symbol.selection_range;
					if (record.symbol.id == document.resource_path()) for (const auto &node : document.syntax_root().children) if (node.kind == "extends_statement") range = node.range;
					add("singleton-inheritance", "Cannot inherit from an engine singleton.", range);
				}
			if (base && !document.classes().front().symbol.is_tool) {
				if (auto *base_document = workspace.find_document(base->symbol.uri); base_document && base_document->classes().front().symbol.is_tool)
					warn("missing-tool", "The base script is a tool but this script is not.", record.symbol.range);
			}
			if (!record.symbol.is_abstract && base) {
				for (const auto *method : workspace.all_members(*base)) {
					if (!method->is_abstract) continue;
					auto *implementation = workspace.find_member(record, method->name);
					if (!implementation || implementation->is_abstract) {
						add("unimplemented-abstract", "Class must implement inherited abstract methods or be marked abstract.", record.symbol.selection_range);
						break;
					}
				}
			}
			for (const auto &member : record.members) {
				if (member.kind == SymbolKind::Variable && (workspace.native_api_.find_utility_function(member.name) || find_gdscript_builtin_function(member.name)))
					warn("shadowed-global-identifier", "Class variable shadows a global function.", member.selection_range);
				if (member.kind == SymbolKind::Variable && member.name.starts_with('_') && !used_members.contains(member.id))
					warn("unused-private-class-variable", "Private class variable is declared but never used.", member.selection_range);
				if (member.kind == SymbolKind::Event && !used_members.contains(member.id)) {
					bool named_use = false;
					walk_syntax(document.syntax_root(), [&](const SyntaxNode &node) {
						if (node.kind != "call" && node.kind != "attribute_call") return true;
						auto *arguments = field(node, "arguments");
						if (!arguments || arguments->children.empty()) return true;
						auto *name = first_identifier(node);
						if (!name) return true;
						auto function = text(document, *name);
						size_t index = function == "Signal" ? 1 : 0;
						if (function != "Signal" && function != "emit_signal" && function != "connect" && function != "disconnect") return true;
						if (index < arguments->children.size()) {
							auto value = string_literal_value(text(document, arguments->children[index]));
							if (value && *value == member.name) named_use = true;
						}
						return true;
					});
					if (!named_use) warn("unused-signal", "Signal is declared but never explicitly used.", member.selection_range);
				}
				if (workspace.native_api_.is_builtin_class(member.name)) add("builtin-shadow", "Member hides a built-in type.", member.selection_range);
				if (base && member.kind != SymbolKind::Method && member.kind != SymbolKind::Constructor && workspace.find_member(*base, member.name))
					add("inherited-member-conflict", "Member already exists in a parent class.", member.selection_range);
				if (member.kind != SymbolKind::Method && member.kind != SymbolKind::Constructor) {
					auto *native_member = workspace.native_api_.find_member(native_base, member.name);
					if (uses_godot_4_8_rules()) {
						if (native_member && (native_member->kind == SymbolKind::Event ||
								native_member->kind == SymbolKind::Property || native_member->kind == SymbolKind::Constant)) {
							add("native-member-conflict", "Member already exists in a native base class.", member.selection_range);
						} else if (!native_base.empty() && workspace.native_api_.has_class(member.name) &&
								!workspace.native_api_.is_builtin_class(member.name)) {
							add("native-class-shadow", "The member \"" + member.name + "\" shadows a native class.", member.selection_range);
						}
					} else if (member.kind == SymbolKind::Variable && native_member) {
						add("native-member-conflict", "Member already exists in a native base class.", member.selection_range);
					}
				}
				if (member.kind != SymbolKind::Method) continue;
				const Symbol *parent = base ? workspace.find_member(*base, member.name) : nullptr;
				const NativeMember *native = parent ? nullptr : workspace.native_api_.find_member(native_base, member.name);
				if (!parent && (!native || native->kind != SymbolKind::Method)) continue;
				if (native && !native->is_virtual) {
					warn("native-method-override", "Method overrides a native method that is not virtual.", member.selection_range);
					continue;
				}
				auto inherited = parent ? script_signature(*parent) : native->signature.value_or(CallableSignature{});
				auto implementation = script_signature(member);
				auto *parent_context = parent ? workspace.find_class(workspace.symbol_owners_.at(parent->id)) : &record;
				size_t required = 0, inherited_required = 0;
				for (const auto &arg : implementation.arguments) required += !arg.has_default;
				for (const auto &arg : inherited.arguments) inherited_required += !arg.has_default;
				bool compatible = required <= inherited_required &&
					(implementation.is_vararg || implementation.arguments.size() >= inherited.arguments.size()) &&
					(!inherited.is_vararg || implementation.is_vararg);
				for (size_t i = 0; i < inherited.arguments.size() && i < implementation.arguments.size(); ++i)
					compatible &= subtype(workspace.type_from_name(implementation.arguments[i].type, &record),
						workspace.type_from_name(inherited.arguments[i].type, parent_context));
				if (!member.declared_type.empty())
					compatible &= subtype(workspace.type_from_name(inherited.return_type, parent_context), workspace.type_from_name(implementation.return_type, &record));
				if (!compatible) add("override-signature", "Function signature does not match the parent.", member.selection_range);
				if (parent && parent->is_static != member.is_static)
					add("override-static", "Static and instance methods cannot override one another.", member.selection_range);
			}
		}
	}

	void check_named_accessors(const SyntaxNode &node, const ResolvedType &property_type) {
		auto *accessors = field(node, "setget");
		if (!accessors || !current_class) return;
		const bool check_pair = uses_godot_4_8_rules();
		ResolvedType getter_type, setter_type;
		for (const auto &candidate : accessors->children) {
			const bool getter = candidate.kind == "getter";
			if (!getter && candidate.kind != "setter") continue;
			auto name = text(document, candidate);
			const Symbol *method = nullptr;
			if (check_pair) {
				auto found = std::find_if(current_class->members.begin(), current_class->members.end(),
						[&](const Symbol &member) { return member.kind == SymbolKind::Method && member.name == name; });
				if (found != current_class->members.end()) method = &*found;
			} else {
				method = workspace.find_member(*current_class, name);
			}
			if (!method) {
				if (check_pair) add("missing-accessor", std::string(getter ? "Getter" : "Setter") + " \"" + name + "\" not found.", node.range);
				continue;
			}
			ResolvedType type;
			if (check_pair) {
				const Symbol *parameter = nullptr;
				size_t parameter_count = 0;
				for (const auto &child : method->children) if (child.is_parameter && !child.is_variadic) {
					parameter = &child;
					++parameter_count;
				}
				if (parameter_count != (getter ? 0u : 1u) || (getter && method->declared_type == "void")) {
					add("accessor-signature", "Function \"" + name + "\" cannot be used as " +
							(getter ? "getter" : "setter") + " because of its signature.", node.range);
					continue;
				}
				const auto &declared = getter ? method->declared_type : parameter->declared_type;
				if (!getter && parameter->is_inferred) {
					std::vector<std::string> stack;
					type = workspace.type_of_symbol(*parameter, document, parameter->range.start, stack);
				} else {
					type = resolve_type_name(declared.empty() ? "Variant" : declared);
				}
			} else if (getter) {
				std::vector<std::string> stack;
				type = workspace.callable_return_type(*method, document, stack);
			} else {
				auto signature = script_signature(*method);
				if (!signature.arguments.empty()) type = resolve_type_name(signature.arguments.front().type);
			}
			if (!workspace.is_assignable(property_type, type)) {
				add("accessor-type", "Accessor type does not match the property type.", node.range);
				continue;
			}
			(getter ? getter_type : setter_type) = std::move(type);
		}
		if (check_pair && getter_type.known() && setter_type.known() &&
				(!field(node, "type") || property_type.kind == TypeKind::Variant) &&
				!workspace.is_assignable(getter_type, setter_type)) {
			add("accessor-type", "Getter with type \"" + getter_type.display() + "\" cannot be used along with setter of type \"" +
					setter_type.display() + "\".", node.range);
		}
	}

	void analyze_class_container(const SyntaxNode &container) {
		for (const auto &node : container.children) {
			if (node.kind == "function_definition" || node.kind == "constructor_definition") analyze_function(node);
			else if (node.kind == "class_definition") {
				if (auto *body = field(node, "body")) analyze_class_container(*body);
			} else if (node.kind == "expression_statement" && uses_godot_4_8_rules() && !node.has_error) {
				if (auto *literal = child_kind(node, "string"))
					warn("standalone-expression", "Standalone expression (the line may have no effect).", literal->range);
			} else if (node.kind == "signal_statement" && uses_godot_4_8_rules() && !node.has_error) {
				if (auto *parameters = child_kind(node, "parameters")) for (const auto &parameter : parameters->children) {
					if (!field(parameter, "type")) if (auto *name = first_identifier(parameter))
						warn_untyped_declaration("Parameter", document.text(*name), parameter.range);
				}
			} else if (node.kind == "variable_statement" || node.kind == "const_statement" ||
				node.kind == "export_variable_statement" || node.kind == "onready_variable_statement") {
				if (node.has_error) continue;
				if (node.kind == "const_statement") continue; // Resolved by the member-constant prepass.
				warn_untyped_variable(node);
				auto *saved = current_class;
				auto saved_static = static_context;
				static_context = child_kind(node, "static_keyword") != nullptr;
				current_class = document.class_at(node.range.start);
				Value initializer;
				if (auto *value = field(node, "value")) initializer = require_value(evaluate(*value), value->range);
				check_declared_assignment(node, initializer);
				bool onready = node.kind == "onready_variable_statement";
				bool exported = node.kind == "export_variable_statement";
				if (auto *annotations = child_kind(node, "annotations")) for (const auto &annotation : annotations->children) {
					if (annotation.kind != "annotation") continue;
					auto *name = first_identifier(annotation);
					if (!name) continue;
					auto spelling = document.text(*name);
					onready |= spelling == "onready";
					exported |= spelling == "export" || spelling.starts_with("export_");
				}
				if (onready && exported) warn("onready-with-export", "Exported variables should not use onready.", node.range);
				if (onready && uses_godot_4_8_rules()) {
					auto *cast = unwrapped_expression(field(node, "value"));
					if (cast && cast->kind == "binary_operator" && operation(*cast) == "as") {
						auto *operand = unwrapped_expression(field(*cast, "left"));
						if (operand && operand->kind == "get_node")
							warn("onready-with-cast", "Prefer assigning the node directly to an explicitly typed variable to get an error if the type is wrong.", cast->range);
					}
				}
				if (!onready) if (auto *value = field(node, "value")) {
					bool uses_node = false;
					walk_syntax(*value, [&](const SyntaxNode &part) {
						if (part.kind == "lambda") return false;
						if (part.kind == "get_node" || ((part.kind == "call" || part.kind == "attribute_call") && first_identifier(part) && text(document, *first_identifier(part)) == "get_node")) uses_node = true;
						return true;
					});
					if (uses_node) warn("get-node-default-without-onready", "Node lookup in a default value requires onready.", node.range);
				}
				ResolvedType property_type;
				if (auto *type_node = field(node, "type")) property_type = inferred_annotation(text(document, *type_node)) ? initializer.type : resolve_type_name(text(document, *type_node));
				check_named_accessors(node, property_type);
				walk_syntax(node, [&](const SyntaxNode &candidate) {
					if (candidate.kind == "set_body") analyze_accessor(candidate, {TypeKind::Void, "void"}, property_type);
					else if (candidate.kind == "get_body") analyze_accessor(candidate, property_type);
					else return true;
					return false;
				});
				current_class = saved;
				static_context = saved_static;
			}
		}
	}
};

std::vector<Diagnostic> SemanticAnalyzer::run(const Workspace &workspace, const Document &document,
		const WarningSuppressions &suppressions) {
	return SemanticAnalyzerImpl(workspace, document, suppressions).run();
}

} // namespace gdscript_lsp
