CXX ?= c++
CC ?= cc
AR ?= ar
DEPS_DIR ?= .deps
BUILD_DIR ?= build
GODOT ?= godot
GODOT_TESTS_DIR ?= $(BUILD_DIR)/godot-tests
PREFIX ?= /usr/local
# CMakeLists.txt owns the version.
LSP_VERSION := $(shell sed -n 's/^project.gdscript-lsp VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)

CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -Wpedantic -pthread -MMD -MP -Isrc \
	-I$(DEPS_DIR)/tree-sitter/lib/include -I$(DEPS_DIR)/json/include -DGDSCRIPT_LSP_VERSION='"$(LSP_VERSION)"'
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -D_DEFAULT_SOURCE -fPIC -I$(DEPS_DIR)/tree-sitter/lib/src \
	-I$(DEPS_DIR)/tree-sitter/lib/include -I$(DEPS_DIR)/tree-sitter-gdscript/src
LDFLAGS += -pthread

CORE_CPP := $(wildcard src/core/*.cpp)
CORE_OBJ := $(patsubst src/%.cpp,$(BUILD_DIR)/%.o,$(CORE_CPP))
TS_OBJ := $(BUILD_DIR)/vendor/tree_sitter.o $(BUILD_DIR)/vendor/gdscript_parser.o $(BUILD_DIR)/vendor/gdscript_scanner.o
LSP_CPP := $(wildcard src/lsp/*.cpp)
LSP_OBJ := $(patsubst src/%.cpp,$(BUILD_DIR)/%.o,$(LSP_CPP))
DEPFILES := $(CORE_OBJ:.o=.d) $(LSP_OBJ:.o=.d) $(BUILD_DIR)/tests/core_tests.d \
	$(BUILD_DIR)/tests/source_lexical_tests.d $(BUILD_DIR)/tests/caret_context_tests.d $(BUILD_DIR)/tests/completion_provider_tests.d \
	$(BUILD_DIR)/tests/incremental_update_tests.d $(BUILD_DIR)/tests/broken_syntax_tests.d $(BUILD_DIR)/tests/large_expression_tests.d $(BUILD_DIR)/tools/dump_tree.d

-include $(DEPFILES)

.PHONY: all deps test benchmark-completion test-conformance test-diagnostics test-engine-bridge test-engine-bridge-godot install clean dump-tree \
	godot-tests test-godot-corpus test-godot-completion godot-corpus-diff
all: $(BUILD_DIR)/gdscript-lsp

deps:
	@tools/fetch_dependencies.sh "$(DEPS_DIR)"

$(BUILD_DIR)/gdscript-lsp: $(CORE_OBJ) $(TS_OBJ) $(LSP_OBJ)
	$(CXX) $^ $(LDFLAGS) -o $@

$(BUILD_DIR)/core-tests: $(CORE_OBJ) $(TS_OBJ) $(BUILD_DIR)/tests/core_tests.o
	$(CXX) $^ $(LDFLAGS) -o $@

$(BUILD_DIR)/source-lexical-tests: $(CORE_OBJ) $(TS_OBJ) $(BUILD_DIR)/tests/source_lexical_tests.o
	$(CXX) $^ $(LDFLAGS) -o $@

$(BUILD_DIR)/caret-context-tests: $(CORE_OBJ) $(TS_OBJ) $(BUILD_DIR)/tests/caret_context_tests.o
	$(CXX) $^ $(LDFLAGS) -o $@

$(BUILD_DIR)/completion-provider-tests: $(CORE_OBJ) $(TS_OBJ) $(BUILD_DIR)/tests/completion_provider_tests.o
	$(CXX) $^ $(LDFLAGS) -o $@

$(BUILD_DIR)/incremental-update-tests: $(CORE_OBJ) $(TS_OBJ) $(BUILD_DIR)/tests/incremental_update_tests.o
	$(CXX) $^ $(LDFLAGS) -o $@

$(BUILD_DIR)/broken-syntax-tests: $(CORE_OBJ) $(TS_OBJ) $(BUILD_DIR)/tests/broken_syntax_tests.o
	$(CXX) $^ $(LDFLAGS) -o $@

$(BUILD_DIR)/large-expression-tests: $(CORE_OBJ) $(TS_OBJ) $(BUILD_DIR)/tests/large_expression_tests.o
	$(CXX) $^ $(LDFLAGS) -o $@

test: $(BUILD_DIR)/source-lexical-tests $(BUILD_DIR)/large-expression-tests $(BUILD_DIR)/core-tests $(BUILD_DIR)/caret-context-tests $(BUILD_DIR)/completion-provider-tests \
		$(BUILD_DIR)/incremental-update-tests $(BUILD_DIR)/broken-syntax-tests $(BUILD_DIR)/gdscript-lsp
	$(BUILD_DIR)/source-lexical-tests
	$(BUILD_DIR)/large-expression-tests
	$(BUILD_DIR)/core-tests
	$(BUILD_DIR)/caret-context-tests
	$(BUILD_DIR)/completion-provider-tests
	$(BUILD_DIR)/incremental-update-tests
	python3 tests/broken_syntax.py $(BUILD_DIR)/gdscript-lsp $(BUILD_DIR)/broken-syntax-tests
	python3 tests/lsp_smoke.py $(BUILD_DIR)/gdscript-lsp
	python3 tests/diagnostics/cases.py $(BUILD_DIR)/gdscript-lsp
	python3 tests/diagnostics/updates.py $(BUILD_DIR)/gdscript-lsp
	python3 tests/diagnostics/parse_errors.py $(BUILD_DIR)/gdscript-lsp
	python3 tests/engine_bridge.py $(BUILD_DIR)/gdscript-lsp

test-engine-bridge: $(BUILD_DIR)/gdscript-lsp
	python3 tests/engine_bridge.py $(BUILD_DIR)/gdscript-lsp

test-engine-bridge-godot: $(BUILD_DIR)/gdscript-lsp
	python3 tests/engine_bridge_godot.py $(BUILD_DIR)/gdscript-lsp "$(GODOT)"

benchmark-completion: $(BUILD_DIR)/gdscript-lsp
	python3 tools/completion_benchmark.py $(BUILD_DIR)/gdscript-lsp \
		--project "$(or $(BENCHMARK_PROJECT),tests/fixtures/completion_providers)" \
		--api "tests/fixtures/basic/extension_api.json" \
		--iterations "$(or $(BENCHMARK_ITERATIONS),100)" \
		--semantic-iterations "$(or $(BENCHMARK_SEMANTIC_ITERATIONS),10)"

test-diagnostics: $(BUILD_DIR)/gdscript-lsp
	python3 tests/diagnostics/cases.py $(BUILD_DIR)/gdscript-lsp
	python3 tests/diagnostics/updates.py $(BUILD_DIR)/gdscript-lsp
	python3 tests/diagnostics/parse_errors.py $(BUILD_DIR)/gdscript-lsp

test-conformance: $(BUILD_DIR)/gdscript-lsp
	python3 tests/diagnostics/oracle.py $(BUILD_DIR)/gdscript-lsp "$(GODOT)"
	python3 tests/diagnostics/parse_errors.py $(BUILD_DIR)/gdscript-lsp --godot "$(GODOT)"

# Godot's own GDScript test corpus, one pinned checkout per version in
# tests/conformance/versions.json. VERSION=4.7 selects one; the default is all.
godot-tests:
	@tools/fetch_godot_tests.sh "$(GODOT_TESTS_DIR)" "$(or $(VERSION),all)"

test-godot-corpus: $(BUILD_DIR)/gdscript-lsp godot-tests
	python3 tests/conformance/godot_corpus.py $(BUILD_DIR)/gdscript-lsp \
		--version "$(or $(VERSION),all)" --corpus-dir "$(GODOT_TESTS_DIR)" $(ARGS)

test-godot-completion: $(BUILD_DIR)/gdscript-lsp godot-tests
	python3 tests/conformance/godot_completion.py $(BUILD_DIR)/gdscript-lsp \
		--version "$(or $(VERSION),all)" --corpus-dir "$(GODOT_TESTS_DIR)" $(ARGS)

godot-corpus-diff: godot-tests
	@test -n "$(OLD)" -a -n "$(NEW)" || (echo "usage: make godot-corpus-diff OLD=4.7 NEW=4.8" && exit 2)
	python3 tools/godot_corpus_diff.py "$(OLD)" "$(NEW)" --corpus-dir "$(GODOT_TESTS_DIR)" $(ARGS)

install: $(BUILD_DIR)/gdscript-lsp
	install -d "$(DESTDIR)$(PREFIX)/bin" "$(DESTDIR)$(PREFIX)/share/gdscript-lsp"
	install -m755 $(BUILD_DIR)/gdscript-lsp "$(DESTDIR)$(PREFIX)/bin/gdscript-lsp"
	for api in data/godot-*-extension-api.json; do \
		install -m644 "$$api" "$(DESTDIR)$(PREFIX)/share/gdscript-lsp/$$(basename "$$api")" || exit 1; \
	done

$(BUILD_DIR)/dump-tree: $(TS_OBJ) $(BUILD_DIR)/tools/dump_tree.o
	$(CXX) $^ $(LDFLAGS) -o $@

dump-tree: $(BUILD_DIR)/dump-tree
	@test -n "$(FILE)" || (echo "usage: make dump-tree FILE=path/to/file.gd" && exit 2)
	$(BUILD_DIR)/dump-tree "$(FILE)"

$(BUILD_DIR)/%.o: src/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/tests/%.o: tests/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/vendor/tree_sitter.o: $(DEPS_DIR)/tree-sitter/lib/src/lib.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/vendor/gdscript_parser.o: $(DEPS_DIR)/tree-sitter-gdscript/src/parser.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/vendor/gdscript_scanner.o: $(DEPS_DIR)/tree-sitter-gdscript/src/scanner.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf "$(BUILD_DIR)"
