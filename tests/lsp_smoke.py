#!/usr/bin/env python3
import io
import json
import os
import pathlib
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time


def packet(value):
    body = json.dumps(value, separators=(",", ":")).encode()
    return f"Content-Length: {len(body)}\r\n\r\n".encode() + body


def read_packet(stream, skip_logs=True):
    # The server logs its native API choice after initialize; most checks read
    # messages in order and skip log notifications.
    while True:
        length = None
        while True:
            line = stream.readline()
            if not line:
                raise RuntimeError("server closed before response")
            if line == b"\r\n":
                break
            if line.lower().startswith(b"content-length:"):
                length = int(line.split(b":", 1)[1])
        message = json.loads(stream.read(length))
        if not (skip_logs and message.get("method") == "window/logMessage"):
            return message


def read_response(stream, request_id):
    while True:
        message = read_packet(stream)
        if message.get("id") == request_id:
            return message


def flatten_symbols(symbols):
    for symbol in symbols:
        yield symbol
        yield from flatten_symbols(symbol.get("children", []))


binary = pathlib.Path(sys.argv[1]).resolve()
root = pathlib.Path("tests/fixtures/basic").resolve()
uri = (root / "consumer.gd").as_uri()
equivalent_uri = uri.replace("consumer.gd", "consumer%2Egd")
outside_root = pathlib.Path(tempfile.gettempdir())
process = subprocess.Popen(
    [str(binary), "--api", str(root / "extension_api.json")],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
)

requests = [
    {
        "jsonrpc": "2.0",
        "id": 1,
        "method": "initialize",
        "params": {
            "rootUri": root.as_uri(),
            "workspaceFolders": [{"uri": root.as_uri(), "name": "basic"}],
        },
    },
    {
        "jsonrpc": "2.0",
        "id": 2,
        "method": "textDocument/completion",
        "params": {"textDocument": {"uri": equivalent_uri}, "position": {"line": 6, "character": 7}},
    },
    {
        "jsonrpc": "2.0",
        "id": 3,
        "method": "gdscript/resolveType",
        "params": {
            "textDocument": {"uri": uri},
            "position": {"line": 6, "character": 4},
            "expression": "local",
        },
    },
    {
        "jsonrpc": "2.0",
        "id": 4,
        "method": "textDocument/documentSymbol",
        "params": {"textDocument": {"uri": equivalent_uri}},
    },
    {
        "jsonrpc": "2.0",
        "id": 5,
        "method": "gdscript/documentSymbols",
        "params": {"textDocument": {"uri": uri}},
    },
    {
        "jsonrpc": "2.0",
        "id": 6,
        "method": "textDocument/documentSymbol",
        "params": {"textDocument": {"uri": (root / "alias_namespace.gd").as_uri()}},
    },
    {
        "jsonrpc": "2.0",
        "id": 70,
        "method": "textDocument/completion",
        "params": {"textDocument": {"uri": equivalent_uri}, "position": {"line": 6, "character": 6}},
    },
]
for request in requests:
    process.stdin.write(packet(request))
process.stdin.flush()

initialize = read_packet(process.stdout)
completion = read_packet(process.stdout)
resolved = read_packet(process.stdout)
standard_outline = read_packet(process.stdout)
rich_outline = read_packet(process.stdout)
namespace_outline = read_packet(process.stdout)
global_completion = read_packet(process.stdout)
assert initialize["result"]["capabilities"]["positionEncoding"] == "utf-16"
completion_items = {item["filterText"]: item for item in completion["result"]["items"]}
completion_order = [item["filterText"] for item in completion["result"]["items"]]
assert {"own", "count", "label", "reference_method"} <= completion_items.keys()
assert completion_items["label"]["label"] == "label()"
assert completion_items["label"]["insertText"] == "label()"
assert completion_items["label"]["detail"] == "func"
assert completion_items["label"]["data"]["gdscriptLsp"]["symbolId"].endswith("::label")
assert completion_items["label"]["data"]["gdscriptLsp"]["provider"] == "semantic"
assert completion_order.index("own") < completion_order.index("CHILD_CONSTANT") < completion_order.index("count")
assert completion_order.index("count") < completion_order.index("BASE_CONSTANT") < completion_order.index("reference_method")
sort_ranks = [item["sortText"] for item in completion["result"]["items"]]
assert sort_ranks == sorted(sort_ranks) and len(sort_ranks) == len(set(sort_ranks))
global_items = {item["filterText"]: item for item in global_completion["result"]["items"]}
assert global_items["RefCounted"]["kind"] == 5
assert global_items["RefCounted"]["insertText"] == "RefCounted"
assert global_items["RefCounted"]["data"]["gdscriptLsp"]["symbolId"] == "native:RefCounted"
assert resolved["result"]["kind"] == "script_class"
assert resolved["result"]["name"] == "ChildThing"
standard_items = list(flatten_symbols(standard_outline["result"]))
standard_child = next(item for item in standard_items if item["name"] == "child")
assert "ChildThing" in standard_child["detail"]
rich_items = list(flatten_symbols(rich_outline["result"]["symbols"]))
rich_child = next(item for item in rich_items if item["name"] == "child")
assert rich_child["resolvedType"]["name"] == "ChildThing"
assert rich_child["origin"]["name"] == "child"
assert rich_child["flags"]["staticTyped"] is True
assert rich_child["flags"]["inferred"] is True
namespace_items = list(flatten_symbols(namespace_outline["result"]))
assert sum(item["name"] == "PhysicalBase" for item in namespace_items) == 1
assert all(child["kind"] != 5 for item in namespace_outline["result"] for child in item.get("children", []))
process.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 7,
            "method": "completionItem/resolve",
            "params": completion_items["label"],
        }
    )
)
process.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 8,
            "method": "gdscript/resolveExpression",
            "params": {
                "textDocument": {"uri": uri},
                "position": {"line": 6, "character": 4},
                "expression": "local",
            },
        }
    )
)
signature_source = (
    "extends RefCounted\n\n"
    "func sample(位置: int, label: String = \"ok\") -> void:\n\tpass\n\n"
    "func inspect() -> void:\n"
    "\tsample(1, \"ok\")\n"
    "\tString(1)\n"
)
process.stdin.write(packet({
    "jsonrpc": "2.0",
    "method": "textDocument/didOpen",
    "params": {"textDocument": {
        "uri": uri, "languageId": "gdscript", "version": 1, "text": signature_source,
    }},
}))
for request_id, line, character in [(71, 6, 11), (72, 7, 9), (73, 6, 16)]:
    process.stdin.write(packet({
        "jsonrpc": "2.0",
        "id": request_id,
        "method": "textDocument/signatureHelp",
        "params": {"textDocument": {"uri": uri}, "position": {"line": line, "character": character}},
    }))
definition_source = (
    "extends RefCounted\n"
    'const Types = preload("res://alias_base.gd")\n'
    "const ExitCode = Types.ExitCode\n"
)
process.stdin.write(packet({
    "jsonrpc": "2.0",
    "method": "textDocument/didOpen",
    "params": {"textDocument": {
        "uri": uri, "languageId": "gdscript", "version": 2, "text": definition_source,
    }},
}))
process.stdin.write(packet({
    "jsonrpc": "2.0",
    "id": 74,
    "method": "textDocument/definition",
    "params": {"textDocument": {"uri": uri}, "position": {"line": 2, "character": 27}},
}))
process.stdin.write(packet({
    "jsonrpc": "2.0",
    "id": 75,
    "method": "textDocument/definition",
    "params": {"textDocument": {"uri": uri}, "position": {"line": 1, "character": 35}},
}))
process.stdin.write(packet({"jsonrpc": "2.0", "id": 9, "method": "shutdown", "params": {}}))
process.stdin.write(packet({"jsonrpc": "2.0", "method": "exit", "params": {}}))
process.stdin.flush()
completion_resolve = read_response(process.stdout, 7)
rich_resolved = read_response(process.stdout, 8)
script_signature = read_response(process.stdout, 71)["result"]
constructor_signature = read_response(process.stdout, 72)["result"]
closed_signature = read_response(process.stdout, 73)["result"]
qualified_definition = read_response(process.stdout, 74)["result"]
path_definition = read_response(process.stdout, 75)["result"]
shutdown = read_response(process.stdout, 9)
assert script_signature["activeSignature"] == 0
assert script_signature["activeParameter"] == 1
assert script_signature["signatures"][0]["activeParameter"] == 1
assert script_signature["signatures"][0]["label"] == (
    'func sample(位置: int, label: String = "ok") -> void'
)
assert script_signature["signatures"][0]["parameters"][0]["label"] == [12, 19]
assert constructor_signature["activeSignature"] == 1
assert constructor_signature["signatures"][1]["activeParameter"] == 0
assert constructor_signature["signatures"][1]["label"] == "func String.new(from: int) -> String"
assert closed_signature is None
assert len(qualified_definition) == 1
assert qualified_definition[0]["uri"].endswith("/alias_base.gd")
assert qualified_definition[0]["range"] == {
    "start": {"line": 4, "character": 5},
    "end": {"line": 4, "character": 13},
}
assert len(path_definition) == 1
assert path_definition[0]["uri"].endswith("/alias_base.gd")
assert path_definition[0]["range"] == {
    "start": {"line": 0, "character": 0},
    "end": {"line": 0, "character": 0},
}
assert completion_resolve["result"]["detail"] == "func"
assert rich_resolved["result"]["type"]["name"] == "ChildThing"
assert rich_resolved["result"]["origin"]["name"] == "local"
assert rich_resolved["result"]["origin"]["symbolId"].split("@", 1)[0].endswith("::local")
assert rich_resolved["result"]["accessPaths"][0]["preferred"] is True
assert initialize["result"]["capabilities"]["completionProvider"]["resolveProvider"] is True
assert " " not in initialize["result"]["capabilities"]["completionProvider"]["triggerCharacters"]
assert initialize["result"]["capabilities"]["signatureHelpProvider"] == {
    "triggerCharacters": ["(", ","], "retriggerCharacters": [","],
}
assert shutdown["result"] is None
assert process.wait(timeout=5) == 0

# No --api: the executable must locate its bundled Godot 4.6 metadata and expose
# native members for a project that has never been opened by Godot.
native_root = pathlib.Path("tests/fixtures/native").resolve()
native_uri = (native_root / "main.gd").as_uri()
native_override_uri = (native_root / "override.gd").as_uri()
process = subprocess.Popen(
    [str(binary)],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
)
for request in [
    {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"rootUri": native_root.as_uri()}},
    {
        "jsonrpc": "2.0",
        "id": 2,
        "method": "textDocument/completion",
        "params": {"textDocument": {"uri": native_uri}, "position": {"line": 3, "character": 4}},
    },
    {
        "jsonrpc": "2.0",
        "method": "textDocument/didOpen",
        "params": {
            "textDocument": {
                "uri": native_override_uri,
                "languageId": "gdscript",
                "version": 1,
                "text": "extends Node\n\nfunc \n",
            }
        },
    },
    {
        "jsonrpc": "2.0",
        "id": 20,
        "method": "textDocument/completion",
        "params": {"textDocument": {"uri": native_override_uri}, "position": {"line": 2, "character": 5}},
    },
    {"jsonrpc": "2.0", "id": 3, "method": "shutdown", "params": {}},
    {"jsonrpc": "2.0", "method": "exit", "params": {}},
]:
    process.stdin.write(packet(request))
process.stdin.flush()
read_response(process.stdout, 1)
native_completion = read_response(process.stdout, 2)
native_override_completion = read_response(process.stdout, 20)
read_response(process.stdout, 3)
native_items = {item["filterText"]: item for item in native_completion["result"]["items"]}
assert {"queue_free", "print_tree"} <= native_items.keys()
assert "Nil" not in native_items
native_override_items = {item["filterText"]: item for item in native_override_completion["result"]["items"]}
assert {"_ready", "_process"} <= native_override_items.keys()
assert native_override_items["_process"]["data"]["gdscriptLsp"]["provider"] == "overrides"
assert process.wait(timeout=5) == 0

# Missing function bodies and recovered parameter lists must survive both
# didOpen and didChange, and the same session must accept subsequent requests.
forward_source = "func test():\n\tvar n = get_nodes()\n\tn.\n\nfunc get_nodes() -> Node:\n\treturn Node.new()\n"
backward_source = "func get_nodes() -> Node:\n\treturn Node.new()\n\nfunc test():\n\tvar n = get_nodes()\n\tn.\n"
repaired_source = "func test():\n\tvar n = Node.new()\n\tn.get_name()\n"
recovery_uri = (native_root / "function_recovery.gd").as_uri()
for case_name, source, position in [
    ("forward function", forward_source, {"line": 2, "character": 3}),
    ("backward function", backward_source, {"line": 5, "character": 3}),
    ("inside parameters", "func get_nodes()\n", {"line": 0, "character": 15}),
    ("after parameters", "func get_nodes()\n", {"line": 0, "character": 16}),
]:
    requests = [{"id": 1, "method": "initialize", "params": {"rootUri": native_root.as_uri()}}]
    for version, text in enumerate([source, repaired_source, source, repaired_source], start=1):
        document = {"uri": recovery_uri, "version": version}
        if version == 1:
            requests.append({"method": "textDocument/didOpen", "params": {
                "textDocument": {**document, "languageId": "gdscript", "text": text},
            }})
        else:
            requests.append({"method": "textDocument/didChange", "params": {
                "textDocument": document, "contentChanges": [{
                    "range": {"start": {"line": 0, "character": 0},
                              "end": {"line": previous_text.count("\n"), "character": 0}},
                    "text": text,
                }],
            }})
        requests.append({"id": version + 1, "method": "textDocument/completion", "params": {
            "textDocument": {"uri": recovery_uri},
            "position": {"line": 2, "character": 3} if version % 2 == 0 else position,
        }})
        previous_text = text
    requests.extend([
        {"id": 6, "method": "shutdown", "params": {}},
        {"method": "exit", "params": {}},
    ])
    process = subprocess.Popen(
        [str(binary)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    try:
        output, errors = process.communicate(
            b"".join(packet({"jsonrpc": "2.0", **request}) for request in requests), timeout=10,
        )
    finally:
        if process.poll() is None:
            process.kill()
            process.communicate()
    assert process.returncode == 0, (case_name, errors.decode())
    stream = io.BytesIO(output)
    responses = {}
    while stream.tell() < len(output):
        response = read_packet(stream)
        if "id" in response:
            responses[response["id"]] = response
    for request_id in range(2, 6):
        assert "result" in responses[request_id], (case_name, responses[request_id])
        items = responses[request_id]["result"]["items"]
        assert isinstance(items, list), (case_name, responses[request_id])
        if request_id in (3, 5) or case_name in ("forward function", "backward function"):
            assert "queue_free" in {item["filterText"] for item in items}, case_name
    assert responses[6]["result"] is None, case_name

# Diagnostics are available through the LSP 3.17 pull request and are also
# pushed after overlays change. A clean overlay must publish an empty list so
# clients remove errors that came from the disk version.
diagnostic_root = pathlib.Path("tests/diagnostics/fixtures/errors").resolve()
diagnostic_uri = (diagnostic_root / "errors.gd").as_uri()
process = subprocess.Popen(
    [
        str(binary),
        "--project",
        str(diagnostic_root),
        "--api",
        str((root / "extension_api.json").resolve()),
    ],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
)
# The explicit project remains authoritative even if a fixed-root integration
# sends unrelated initialization metadata.
process.stdin.write(packet({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"rootUri": root.as_uri()}}))
process.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 2,
            "method": "textDocument/diagnostic",
            "params": {"textDocument": {"uri": diagnostic_uri}},
        }
    )
)
process.stdin.flush()
diagnostic_initialize = read_packet(process.stdout)
assert diagnostic_initialize["result"]["capabilities"]["diagnosticProvider"]["interFileDependencies"] is True
pulled = read_packet(process.stdout)
pulled_codes = {item["code"] for item in pulled["result"]["items"]}
assert {"duplicate-symbol", "unknown-type", "type-mismatch"} <= pulled_codes

semantic_uri = (diagnostic_root / "semantic_errors.gd").as_uri()
process.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 3,
            "method": "textDocument/diagnostic",
            "params": {"textDocument": {"uri": semantic_uri}},
        }
    )
)
process.stdin.flush()
semantic_pull = read_packet(process.stdout)
semantic_codes = {item["code"] for item in semantic_pull["result"]["items"]}
assert {
    "undefined-identifier",
    "undefined-function",
    "unknown-member",
    "not-callable",
    "argument-count",
    "argument-type",
    "return-type-mismatch",
    "missing-return-path",
} <= semantic_codes

fixed_source = "extends RefCounted\n\nvar value: int = 1\n"
process.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {"textDocument": {"uri": diagnostic_uri, "languageId": "gdscript", "version": 4, "text": fixed_source}},
        }
    )
)
process.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 4,
            "method": "textDocument/diagnostic",
            "params": {"textDocument": {"uri": diagnostic_uri}},
        }
    )
)
process.stdin.flush()
clearing_push = None
fixed_pull = None
while clearing_push is None or fixed_pull is None:
    message = read_packet(process.stdout)
    if message.get("method") == "textDocument/publishDiagnostics" and message["params"]["uri"] == diagnostic_uri:
        clearing_push = message
    if message.get("id") == 4:
        fixed_pull = message
assert clearing_push is not None
assert clearing_push["params"]["version"] == 4
assert clearing_push["params"]["diagnostics"] == []
assert fixed_pull["result"]["items"] == []

# A buffer flush immediately followed by completion must not sit behind
# dependency diagnostics. Unrelated documents are not revisited.
process.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": diagnostic_uri, "version": 5},
                "contentChanges": [{"text": fixed_source}],
            },
        }
    )
)
process.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 40,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": diagnostic_uri}, "position": {"line": 2, "character": 17}},
        }
    )
)
process.stdin.flush()
foreign_diagnostic_before_completion = False
while True:
    message = read_packet(process.stdout)
    if message.get("method") == "textDocument/publishDiagnostics":
        foreign_diagnostic_before_completion |= message["params"]["uri"] != diagnostic_uri
    if message.get("id") == 40:
        assert message["result"]["items"]
        builtin = {item["filterText"]: item for item in message["result"]["items"]}["is_instance_of"]
        assert builtin["label"] == "is_instance_of(\u2026)"
        assert builtin["insertText"] == "is_instance_of"
        assert "insertTextFormat" not in builtin
        break
assert not foreign_diagnostic_before_completion

for request in [
    {"jsonrpc": "2.0", "id": 5, "method": "shutdown", "params": {}},
    {"jsonrpc": "2.0", "method": "exit", "params": {}},
]:
    process.stdin.write(packet(request))
process.stdin.flush()
while True:
    shutdown = read_packet(process.stdout)
    if shutdown.get("method") == "textDocument/publishDiagnostics":
        assert shutdown["params"]["uri"] == diagnostic_uri
    if shutdown.get("id") == 5:
        break
assert shutdown["id"] == 5 and shutdown["result"] is None
assert process.wait(timeout=5) == 0


def initialize_server(params, *, args=(), cwd=None):
    server = subprocess.Popen(
        [str(binary), *map(str, args)],
        cwd=cwd,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    server.stdin.write(packet({"jsonrpc": "2.0", "id": 100, "method": "initialize", "params": params}))
    server.stdin.flush()
    return server, read_packet(server.stdout)


def stop_server(server):
    server.stdin.write(packet({"jsonrpc": "2.0", "id": 101, "method": "shutdown", "params": {}}))
    server.stdin.write(packet({"jsonrpc": "2.0", "method": "exit", "params": {}}))
    server.stdin.flush()
    response = read_packet(server.stdout)
    while response.get("id") != 101:
        response = read_packet(server.stdout)
    assert response["id"] == 101 and response["result"] is None
    assert server.wait(timeout=5) == 0


# Recursive member chains return the final receiver's members. Once member
# access has been recognized, an unresolved receiver must serialize as an
# explicit empty CompletionList rather than falling back to visible scope.
server, response = initialize_server(
    {"rootUri": root.as_uri()}, args=("--api", root / "extension_api.json")
)
assert response["result"]["serverInfo"]["name"] == "gdscript-lsp"
chain_uri = (root / "return_inference.gd").as_uri()
chain_source = (
    (root / "return_inference.gd").read_text()
    + "\n\tNamespace.Factory.make().functions.keys().\n\tins().missing\n"
)
repeated_call_line = len(chain_source.splitlines()) - 2
unresolved_line = len(chain_source.splitlines()) - 1
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": chain_uri,
                    "languageId": "gdscript",
                    "version": 8,
                    "text": chain_source,
                }
            },
        }
    )
)
for request_id, position in (
    (110, (12, 36)),
    (111, (unresolved_line, 7)),
    (112, (repeated_call_line, 43)),
):
    server.stdin.write(
        packet(
            {
                "jsonrpc": "2.0",
                "id": request_id,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": chain_uri},
                    "position": {"line": position[0], "character": position[1]},
                },
            }
        )
    )
server.stdin.flush()
member_completion = None
unresolved_completion = None
repeated_call_completion = None
while member_completion is None or unresolved_completion is None or repeated_call_completion is None:
    message = read_packet(server.stdout)
    if message.get("id") == 110:
        member_completion = message["result"]
    elif message.get("id") == 111:
        unresolved_completion = message["result"]
    elif message.get("id") == 112:
        repeated_call_completion = message["result"]
assert {item["filterText"] for item in member_completion["items"]} >= {"keys", "size"}
assert unresolved_completion == {"isIncomplete": False, "items": []}
assert {item["filterText"] for item in repeated_call_completion["items"]} == {"append_array"}
stop_server(server)


# Regression for the real Gote failure: a leading blank line used to make the
# expected-value scan revisit byte one forever. That stranded later changes,
# diagnostics, cancellation, and shutdown behind the completion request.
server, response = initialize_server(
    {
        "rootUri": root.as_uri(),
        "initializationOptions": {"gdscriptLsp": {"diagnostics": {"pollIntervalMs": 0}}},
    },
    args=("--api", root / "extension_api.json"),
)
assert response["result"]["serverInfo"]["name"] == "gdscript-lsp"
leading_uri = (root / "consumer.gd").as_uri().replace("consumer.gd", "consumer%2Egd")
leading_source = (
    "\nextends RefCounted\n\nfunc inspect() -> void:\n"
    "\tvar class_obj: Dictionary = {}\n\tvar class = 1\n"
)
messages = queue.Queue()


def read_leading_messages():
    try:
        while True:
            messages.put(read_packet(server.stdout))
    except (EOFError, RuntimeError):
        return


reader = threading.Thread(target=read_leading_messages, daemon=True)
reader.start()


def leading_message(predicate, timeout=2.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            message = messages.get(timeout=max(0.01, deadline - time.monotonic()))
        except queue.Empty:
            break
        if predicate(message):
            return message
    raise AssertionError("timed out waiting for leading-newline LSP response")


server.stdin.write(packet({"jsonrpc": "2.0", "method": "initialized", "params": {}}))
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": leading_uri,
                    "languageId": "gdscript",
                    "version": 1,
                    "text": leading_source,
                }
            },
        }
    )
)
server.stdin.flush()
initial_diagnostic = leading_message(
    lambda message: message.get("method") == "textDocument/publishDiagnostics"
    and message["params"]["uri"] == leading_uri
    and message["params"].get("version") == 1
)
assert any(item["code"] == "syntax-error" for item in initial_diagnostic["params"]["diagnostics"])

incomplete_source = leading_source.replace("\tvar class = 1\n", "\tc\n")
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": leading_uri, "version": 2},
                "contentChanges": [{"text": incomplete_source}],
            },
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 130,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": leading_uri}, "position": {"line": 5, "character": 2}},
        }
    )
)
server.stdin.flush()
scope_completion = leading_message(lambda message: message.get("id") == 130)
assert "class_obj" in {item["filterText"] for item in scope_completion["result"]["items"]}

valid_source = incomplete_source.replace("\tc\n", "\tclass_obj\n")
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": leading_uri, "version": 3},
                "contentChanges": [{"text": valid_source}],
            },
        }
    )
)
server.stdin.flush()
current_diagnostic = leading_message(
    lambda message: message.get("method") == "textDocument/publishDiagnostics"
    and message["params"]["uri"] == leading_uri
    and message["params"].get("version") == 3
)
assert all('Identifier "c"' not in item["message"] for item in current_diagnostic["params"]["diagnostics"])

member_source = valid_source.replace("\tclass_obj\n", "\tclass_obj.\n")
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": leading_uri, "version": 4},
                "contentChanges": [{"text": member_source}],
            },
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 131,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": leading_uri}, "position": {"line": 5, "character": 11}},
        }
    )
)
server.stdin.flush()
member_completion = leading_message(lambda message: message.get("id") == 131)
assert member_completion["result"]["isIncomplete"] is False

recovered_type_source = (
    "extends RefCounted\n\nfunc inspect() -> void:\n"
    "\tvar class_obj: Dictionary = {}\n"
    "\tvar test_var:\n\t# do not absorb this comment\n"
    "\tvar n = Missing.Type.VALUE\n\tmissing_after\n"
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": leading_uri, "version": 5},
                "contentChanges": [{"text": recovered_type_source}],
            },
        }
    )
)
server.stdin.flush()
recovered_type_diagnostic = leading_message(
    lambda message: message.get("method") == "textDocument/publishDiagnostics"
    and message["params"]["uri"] == leading_uri
    and message["params"].get("version") == 5
)
recovered_items = recovered_type_diagnostic["params"]["diagnostics"]
assert any(item["code"] == "syntax-error" and item["message"] == 'Expected type after ":".' for item in recovered_items)
assert not any(item["code"] == "unknown-type" and "do not absorb" in item["message"] for item in recovered_items)
assert any(item["code"] == "undefined-identifier" and "missing_after" in item["message"] for item in recovered_items)

recovered_value_source = (
    "extends RefCounted\n\nfunc inspect() -> void:\n"
    "\tvar class_obj: Dictionary = {}\n\tvar test_var =\n\tmissing_after\n"
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": leading_uri, "version": 6},
                "contentChanges": [{"text": recovered_value_source}],
            },
        }
    )
)
server.stdin.flush()
recovered_value_diagnostic = leading_message(
    lambda message: message.get("method") == "textDocument/publishDiagnostics"
    and message["params"]["uri"] == leading_uri
    and message["params"].get("version") == 6
)
assert any(
    item["code"] == "syntax-error" and item["message"] == 'Expected expression after "=".'
    for item in recovered_value_diagnostic["params"]["diagnostics"]
)

post_recovery_source = recovered_value_source.replace("\tvar test_var =\n", "\tvar test_var = {}\n").replace(
    "\tmissing_after\n", "\tclass_obj.k\n"
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": leading_uri, "version": 7},
                "contentChanges": [{"text": post_recovery_source}],
            },
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 132,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": leading_uri}, "position": {"line": 5, "character": 12}},
        }
    )
)
server.stdin.flush()
post_recovery_completion = leading_message(lambda message: message.get("id") == 132)
assert "keys" in {item["filterText"] for item in post_recovery_completion["result"]["items"]}, post_recovery_completion

incomplete_comparison_source = (
    "enum EditState { READY, STOPPED }\n\nfunc inspect() -> void:\n"
    "\tvar state = EditState.READY\n\tif state == "
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": leading_uri, "version": 8},
                "contentChanges": [{"text": incomplete_comparison_source}],
            },
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 133,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": leading_uri}, "position": {"line": 4, "character": 13}},
        }
    )
)
server.stdin.flush()
comparison_completion = leading_message(lambda message: message.get("id") == 133)
assert {"EditState.READY", "EditState.STOPPED"} <= {
    item["filterText"] for item in comparison_completion["result"]["items"]
}

incomplete_match_source = (
    "enum EditState { READY, STOPPED }\n\nfunc inspect() -> void:\n"
    "\tvar state = EditState.READY\n\tmatch state:\n\t\ts"
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": leading_uri, "version": 9},
                "contentChanges": [{"text": incomplete_match_source}],
            },
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 134,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": leading_uri}, "position": {"line": 5, "character": 3}},
        }
    )
)
server.stdin.flush()
match_completion = leading_message(lambda message: message.get("id") == 134)
assert {"EditState.READY", "EditState.STOPPED"} <= {
    item["filterText"] for item in match_completion["result"]["items"]
}

server.stdin.write(packet({"jsonrpc": "2.0", "id": 135, "method": "shutdown", "params": {}}))
server.stdin.flush()
shutdown = leading_message(lambda message: message.get("id") == 135)
assert shutdown["result"] is None
server.stdin.write(packet({"jsonrpc": "2.0", "method": "exit", "params": {}}))
server.stdin.flush()
assert server.wait(timeout=2) == 0


# The portable disk poll discovers scripts created and removed outside the
# client. Adding a global class must invalidate its previously unresolved
# consumers; deleting it must invalidate those consumers through the old graph.
with tempfile.TemporaryDirectory(prefix="gdscript-lsp-poll-") as temporary:
    poll_root = pathlib.Path(temporary).resolve()
    (poll_root / "project.godot").write_text('[application]\nconfig/name="Poll fixture"\n')
    consumer_path = poll_root / "consumer.gd"
    consumer_path.write_text("extends RefCounted\n\nvar item: PollType\n")
    poll_server, response = initialize_server(
        {
            "rootUri": poll_root.as_uri(),
            "initializationOptions": {"gdscriptLsp": {"diagnostics": {"pollIntervalMs": 100}}},
        },
        args=("--api", root / "extension_api.json"),
    )
    assert response["result"]["serverInfo"]["name"] == "gdscript-lsp"
    poll_messages = queue.Queue()

    def read_poll_messages():
        try:
            while True:
                poll_messages.put(read_packet(poll_server.stdout))
        except (EOFError, RuntimeError):
            return

    poll_reader = threading.Thread(target=read_poll_messages, daemon=True)
    poll_reader.start()

    def poll_diagnostic(predicate, timeout=4.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                message = poll_messages.get(timeout=max(0.01, deadline - time.monotonic()))
            except queue.Empty:
                break
            if (
                message.get("method") == "textDocument/publishDiagnostics"
                and message["params"]["uri"] == consumer_path.as_uri()
                and predicate(message["params"]["diagnostics"])
            ):
                return message
        raise AssertionError("timed out waiting for dependency-aware polled diagnostics")

    poll_server.stdin.write(packet({"jsonrpc": "2.0", "method": "initialized", "params": {}}))
    poll_server.stdin.flush()
    poll_diagnostic(lambda diagnostics: any(item["code"] == "unknown-type" for item in diagnostics))

    external_type = poll_root / "poll_type.gd"
    external_type.write_text("class_name PollType\nextends RefCounted\n")
    poll_diagnostic(lambda diagnostics: diagnostics == [])

    external_type.unlink()
    poll_diagnostic(lambda diagnostics: any(item["code"] == "unknown-type" for item in diagnostics))

    poll_server.stdin.write(packet({"jsonrpc": "2.0", "id": 140, "method": "shutdown", "params": {}}))
    poll_server.stdin.flush()
    deadline = time.monotonic() + 2
    while True:
        response = poll_messages.get(timeout=max(0.01, deadline - time.monotonic()))
        if response.get("id") == 140:
            break
    assert response["result"] is None
    poll_server.stdin.write(packet({"jsonrpc": "2.0", "method": "exit", "params": {}}))
    poll_server.stdin.flush()
    assert poll_server.wait(timeout=2) == 0


# Completion provider settings use initializationOptions and the standard live
# configuration notification; changing a feature does not require reindexing.
server, response = initialize_server(
    {
        "rootUri": diagnostic_root.as_uri(),
        "initializationOptions": {"gdscriptLsp": {"completion": {"enums": False}}},
    },
    args=("--api", root / "extension_api.json"),
)
assert response["result"]["serverInfo"]["name"] == "gdscript-lsp"
enum_source = (diagnostic_root / "semantic_valid.gd").read_text()
enum_uri = (diagnostic_root / "semantic_valid.gd").as_uri()
enum_line = next(i for i, line in enumerate(enum_source.splitlines()) if "var mode: FileAccess.ModeFlags" in line)
enum_column = enum_source.splitlines()[enum_line].index("= ") + 2
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 120,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": enum_uri}, "position": {"line": enum_line, "character": enum_column}},
        }
    )
)
server.stdin.flush()
disabled_items = {item["filterText"] for item in read_packet(server.stdout)["result"]["items"]}
assert "FileAccess.WRITE" not in disabled_items
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "workspace/didChangeConfiguration",
            "params": {"settings": {"gdscriptLsp": {"completion": {"enums": True}}}},
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 121,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": enum_uri}, "position": {"line": enum_line, "character": enum_column}},
        }
    )
)
server.stdin.flush()
enabled_items = {item["filterText"] for item in read_packet(server.stdout)["result"]["items"]}
assert {"FileAccess.READ", "FileAccess.WRITE"} <= enabled_items
stop_server(server)

# The serialized completion path uses the same nested comparison, member,
# structural-colon, and foreign constructor contexts as the core API.
caret_root = pathlib.Path("tests/fixtures/caret_completion").resolve()
caret_uri = (caret_root / "main.gd").as_uri()
caret_source = (
    "extends RefCounted\n\n"
    "const TF = ContextRoot.Utils.Profile.TimeFunction.TimeScale\n\n"
    "enum LocalState { IDLE, READY }\n"
    "enum OtherState { FIRST, SECOND }\n\n"
    "func inspect() -> void:\n"
    "\tvar n := OtherState.FIRST\n"
    "\tvar em: LocalState\n"
    "\tif (em != LocalState.IDLE) or n == OtherState.FIRST:\n"
    "\t\tpass\n"
    "\tContextRoot.Utils.Profile.TimeFunction.new(\"\", TF.USEC)\n"
    "\tContextRoot.Utils.Profile.TimeFunction.new(\"\", \"bad\")\n"
)


def caret_position(needle):
    offset = caret_source.index(needle) + len(needle)
    before = caret_source[:offset]
    return {"line": before.count("\n"), "character": len(before.rsplit("\n", 1)[-1])}


server, response = initialize_server(
    {"rootUri": caret_root.as_uri()}, args=("--api", root / "extension_api.json")
)
assert response["result"]["serverInfo"]["name"] == "gdscript-lsp"
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": caret_uri,
                    "languageId": "gdscript",
                    "version": 1,
                    "text": caret_source,
                }
            },
        }
    )
)
for request_id, needle in (
    (140, "n == "),
    (141, 'new("", '),
    (143, "OtherState.FIRST:"),
    (144, "TF."),
):
    server.stdin.write(
        packet(
            {
                "jsonrpc": "2.0",
                "id": request_id,
                "method": "textDocument/completion",
                "params": {"textDocument": {"uri": caret_uri}, "position": caret_position(needle)},
            }
        )
    )
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 142,
            "method": "textDocument/diagnostic",
            "params": {"textDocument": {"uri": caret_uri}},
        }
    )
)
server.stdin.flush()
caret_responses = {}
while len(caret_responses) < 5:
    message = read_packet(server.stdout)
    if message.get("id") in (140, 141, 142, 143, 144):
        caret_responses[message["id"]] = message["result"]
comparison_items = {item["filterText"] for item in caret_responses[140]["items"]}
constructor_items = {item["filterText"] for item in caret_responses[141]["items"]}
colon_items = {item["filterText"] for item in caret_responses[143]["items"]}
member_items = {item["filterText"] for item in caret_responses[144]["items"]}
assert "OtherState.FIRST" in comparison_items
assert {"TF.MSEC", "ContextRoot.Utils.Profile.TimeFunction.TimeScale.MSEC"} <= constructor_items
assert not colon_items
assert {"MSEC", "USEC"} <= member_items
assert "TF.MSEC" not in member_items
assert any(item["code"] == "argument-type" for item in caret_responses[142]["items"])
stop_server(server)

# Each portable completion provider is serialized at least once through the
# stdio transport. Exhaustive context behavior remains in the C++ provider
# suite so this section stays a protocol smoke test rather than a duplicate.
provider_root = pathlib.Path("tests/fixtures/completion_providers").resolve()
provider_uri = (provider_root / "main.gd").as_uri()
provider_source = (
    "extends CompletionProviderBase\n\n"
    "enum State { IDLE, READY }\n\n"
    "class Product:\n"
    "\tvar title: String\n"
    "\tvar _private: int\n"
    "\tfunc _init(required: int) -> void: pass\n"
    "\tfunc build() -> void: pass\n\n"
    "func inspect(target: Product) -> void:\n"
    "\tvar state: State = \n"
    "\tvar typed: \n"
    "\tvar product: Product = \n"
    "\ttarget.call(\"\")\n"
    "\tprint(target.)\n"
    "\tProduct.\n"
    "\tCompletionProviderBase.\n"
    "\tif true:\n"
)


def provider_position(needle):
    offset = provider_source.index(needle) + len(needle)
    before = provider_source[:offset]
    return {"line": before.count("\n"), "character": len(before.rsplit("\n", 1)[-1])}


server, response = initialize_server(
    {
        "rootUri": provider_root.as_uri(),
        "capabilities": {
            "textDocument": {
                "completion": {"completionItem": {"snippetSupport": True}}
            }
        },
    },
    args=("--api", root / "extension_api.json"),
)
assert response["result"]["serverInfo"]["name"] == "gdscript-lsp"
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": provider_uri,
                    "languageId": "gdscript",
                    "version": 1,
                    "text": provider_source,
                }
            },
        }
    )
)
provider_needles = {
    150: "var state: State = ",
    151: "var typed: ",
    152: "var product: Product = ",
    153: 'target.call("',
    154: "print(target.",
    155: "if true:",
    158: "Product.",
    160: "CompletionProviderBase.",
}
for request_id, needle in provider_needles.items():
    server.stdin.write(
        packet(
            {
                "jsonrpc": "2.0",
                "id": request_id,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": provider_uri},
                    "position": provider_position(needle),
                },
            }
        )
    )
server.stdin.flush()
provider_responses = {}
while len(provider_responses) < len(provider_needles):
    message = read_packet(server.stdout)
    if message.get("id") in provider_needles:
        provider_responses[message["id"]] = message["result"]


def items_by_filter(response):
    return {item["filterText"]: item for item in response["items"]}


enum_items = items_by_filter(provider_responses[150])
type_items = items_by_filter(provider_responses[151])
constructor_items = items_by_filter(provider_responses[152])
string_items = items_by_filter(provider_responses[153])
private_items = items_by_filter(provider_responses[154])
class_items = provider_responses[158]["items"]
global_class_items = provider_responses[160]["items"]
assert enum_items["State.IDLE"]["data"]["gdscriptLsp"]["provider"] == "enums"
assert type_items["Product"]["data"]["gdscriptLsp"]["provider"] == "extendedTypeHints"
assert constructor_items["Product.new"]["data"]["gdscriptLsp"]["provider"] == "constructors"
assert constructor_items["Product.new"]["insertText"] == "Product.new(${1})$0"
assert constructor_items["Product.new"]["insertTextFormat"] == 2
assert string_items["build"]["data"]["gdscriptLsp"]["provider"] == "memberStrings"
assert string_items["build"]["insertText"] == "build"
assert "insertTextFormat" not in string_items["build"]
assert "title" in private_items and "_private" not in private_items
assert private_items["build"]["insertText"] == "build()"
assert "insertTextFormat" not in private_items["build"]
assert class_items[0]["filterText"] == "new"
assert class_items[0]["insertText"] == "new(${1})$0"
assert class_items[0]["insertTextFormat"] == 2
assert class_items[0]["data"]["gdscriptLsp"]["provider"] == "constructors"
assert sum(item["filterText"] == "new" for item in class_items) == 1
assert not {"get_class", "get_rid", "can_instantiate"} & {
    item["filterText"] for item in class_items
}
assert "inherited_static" in {item["filterText"] for item in global_class_items}
assert not {"inherited_method", "get_class", "get_rid", "can_instantiate"} & {
    item["filterText"] for item in global_class_items
}
assert provider_responses[155]["items"] == []

# Resolving an item preserves the insertion fields originally selected for the
# session, even when the insertion style is subsequently reconfigured.
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 161,
            "method": "completionItem/resolve",
            "params": constructor_items["Product.new"],
        }
    )
)
server.stdin.flush()
resolved_constructor = read_response(server.stdout, 161)["result"]
assert resolved_constructor["insertText"] == "Product.new(${1})$0"
assert resolved_constructor["insertTextFormat"] == 2

server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "workspace/didChangeConfiguration",
            "params": {
                "settings": {
                    "gdscriptLsp": {"completion": {"callableInsertStyle": "name"}}
                }
            },
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 162,
            "method": "textDocument/completion",
            "params": {
                "textDocument": {"uri": provider_uri},
                "position": provider_position("var product: Product = "),
            },
        }
    )
)
server.stdin.flush()
name_constructor = items_by_filter(read_response(server.stdout, 162)["result"])["Product.new"]
assert name_constructor["insertText"] == "Product.new"
assert "insertTextFormat" not in name_constructor

class_access_source = (
    "extends CompletionProviderBase\n\n"
    "class Product:\n"
    "\tfunc build() -> void: pass\n\n"
    "func inspect() -> void:\n"
    "\tProduct.build()\n"
    "\tCompletionProviderBase.get_rid()\n"
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": provider_uri, "version": 2},
                "contentChanges": [{"text": class_access_source}],
            },
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 159,
            "method": "textDocument/diagnostic",
            "params": {"textDocument": {"uri": provider_uri}},
        }
    )
)
server.stdin.flush()
class_access_diagnostics = read_response(server.stdout, 159)["result"]["items"]
assert [item["code"] for item in class_access_diagnostics] == [
    "instance-member-access",
    "instance-member-access",
]

override_source = "extends CompletionProviderBase\n\nfunc \n"
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": provider_uri, "version": 3},
                "contentChanges": [{"text": override_source}],
            },
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 156,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": provider_uri}, "position": {"line": 2, "character": 5}},
        }
    )
)
server.stdin.flush()
override_response = read_response(server.stdout, 156)["result"]
override_items = items_by_filter(override_response)
assert override_items["inherited_typed"]["data"]["gdscriptLsp"]["provider"] == "overrides"
assert override_items["inherited_typed"]["insertText"] == (
    "inherited_typed(value: int = 4, ...rest) -> String:\n\tpass"
)
assert "_native_virtual" in override_items and "reference_method" not in override_items

keyword_source = "extends CompletionProviderBase\n\nfunc inspect() -> void:\n\treturn"
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didChange",
            "params": {
                "textDocument": {"uri": provider_uri, "version": 4},
                "contentChanges": [{"text": keyword_source}],
            },
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 157,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": provider_uri}, "position": {"line": 3, "character": 7}},
        }
    )
)
server.stdin.flush()
assert read_response(server.stdout, 157)["result"]["items"] == []
stop_server(server)

# Clients that deliberately auto-pair an opener inserted by completion can
# retain the native Godot/Gote convention through initialization options.
server, response = initialize_server(
    {
        "rootUri": provider_root.as_uri(),
        "initializationOptions": {
            "gdscriptLsp": {"completion": {"callableInsertStyle": "openParen"}}
        },
    },
    args=("--api", root / "extension_api.json"),
)
assert response["result"]["serverInfo"]["name"] == "gdscript-lsp"
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": provider_uri,
                    "languageId": "gdscript",
                    "version": 1,
                    "text": provider_source,
                }
            },
        }
    )
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 163,
            "method": "textDocument/completion",
            "params": {
                "textDocument": {"uri": provider_uri},
                "position": provider_position("var product: Product = "),
            },
        }
    )
)
server.stdin.flush()
open_constructor = items_by_filter(read_response(server.stdout, 163)["result"])["Product.new"]
assert open_constructor["insertText"] == "Product.new("
assert "insertTextFormat" not in open_constructor
stop_server(server)


# Older clients may only send rootPath, and clients with no root metadata may
# rely on the server process working directory.
server, response = initialize_server({"rootPath": str(root), "rootUri": None}, cwd=outside_root)
assert response["result"]["serverInfo"]["name"] == "gdscript-lsp"
stop_server(server)

server, response = initialize_server({"rootUri": None, "workspaceFolders": None}, cwd=root)
assert response["result"]["serverInfo"]["name"] == "gdscript-lsp"
stop_server(server)

# File URI decoding must accept the percent escapes emitted for paths with spaces.
if os.name != "nt":
    with tempfile.TemporaryDirectory(prefix="gdscript lsp ") as temporary:
        linked_root = pathlib.Path(temporary) / "linked project"
        linked_root.symlink_to(root, target_is_directory=True)
        server, response = initialize_server({"rootUri": linked_root.as_uri()}, cwd=outside_root)
        assert response["result"]["serverInfo"]["name"] == "gdscript-lsp"
        stop_server(server)

# A request before initialize gets the standard lifecycle error, without
# preventing a subsequent valid initialization.
server = subprocess.Popen(
    [str(binary)], cwd=outside_root, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE
)
server.stdin.write(
    packet(
        {
            "jsonrpc": "2.0",
            "id": 102,
            "method": "textDocument/completion",
            "params": {"textDocument": {"uri": uri}, "position": {"line": 0, "character": 0}},
        }
    )
)
server.stdin.write(
    packet({"jsonrpc": "2.0", "id": 103, "method": "initialize", "params": {"rootUri": root.as_uri()}})
)
server.stdin.flush()
assert read_packet(server.stdout)["error"]["code"] == -32002
assert read_packet(server.stdout)["result"]["serverInfo"]["name"] == "gdscript-lsp"
stop_server(server)

# Ambiguous and absent roots fail initialization clearly instead of silently
# selecting a project or exiting before the client receives a response.
server, response = initialize_server(
    {
        "workspaceFolders": [
            {"uri": root.as_uri(), "name": "basic"},
            {"uri": diagnostic_root.as_uri(), "name": "diagnostics"},
        ]
    },
    cwd=outside_root,
)
assert response["error"]["code"] == -32602
assert "multiple Godot project roots" in response["error"]["message"]
server.stdin.write(packet({"jsonrpc": "2.0", "method": "exit", "params": {}}))
server.stdin.flush()
assert server.wait(timeout=5) == 1

with tempfile.TemporaryDirectory() as empty_root:
    server, response = initialize_server({"rootUri": pathlib.Path(empty_root).as_uri()}, cwd=empty_root)
    assert response["error"]["code"] == -32602
    assert "no Godot project found" in response["error"]["message"]
    server.stdin.write(packet({"jsonrpc": "2.0", "method": "exit", "params": {}}))
    server.stdin.flush()
    assert server.wait(timeout=5) == 1


def connect_tcp(port):
    deadline = time.monotonic() + 5
    while True:
        try:
            client = socket.create_connection(("127.0.0.1", port), timeout=0.2)
            client.settimeout(5)
            return client
        except OSError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.02)


def stop_tcp_session(stream, request_id):
    stream.write(packet({"jsonrpc": "2.0", "id": request_id, "method": "shutdown", "params": {}}))
    stream.write(packet({"jsonrpc": "2.0", "method": "exit", "params": {}}))
    stream.flush()
    response = read_response(stream, request_id)
    assert response["result"] is None


# Space-prefix completion is opt-in at startup. Trigger-character requests are
# admitted only after one of the normal completion prefixes; explicit requests
# remain unrestricted.
space_server, space_initialize = initialize_server(
    {"rootUri": caret_root.as_uri()},
    args=("--space-prefix", "--api", root / "extension_api.json"),
)
assert " " in space_initialize["result"]["capabilities"]["completionProvider"]["triggerCharacters"]
space_uri = (caret_root / "space_prefix.gd").as_uri()
space_prelude = (
    "extends RefCounted\n\n"
    "enum LocalState { IDLE, READY }\n\n"
    "func accept_state(value: LocalState) -> void:\n\tpass\n\n"
    "func accept_pair(first: LocalState, second: LocalState) -> void:\n\tpass\n\n"
    "func inspect() -> void:\n\tvar state: LocalState = LocalState.IDLE\n"
)


def request_space_completion(source, version, request_id, trigger_kind=2):
    method = "textDocument/didOpen" if version == 1 else "textDocument/didChange"
    if version == 1:
        params = {
            "textDocument": {
                "uri": space_uri,
                "languageId": "gdscript",
                "version": version,
                "text": source,
            }
        }
    else:
        params = {
            "textDocument": {"uri": space_uri, "version": version},
            "contentChanges": [{"text": source}],
        }
    space_server.stdin.write(packet({"jsonrpc": "2.0", "method": method, "params": params}))
    position = {
        "line": source.count("\n"),
        "character": len(source.rsplit("\n", 1)[-1]),
    }
    context = {"triggerKind": trigger_kind}
    if trigger_kind == 2:
        context["triggerCharacter"] = " "
    space_server.stdin.write(
        packet(
            {
                "jsonrpc": "2.0",
                "id": request_id,
                "method": "textDocument/completion",
                "params": {
                    "textDocument": {"uri": space_uri},
                    "position": position,
                    "context": context,
                },
            }
        )
    )
    space_server.stdin.flush()
    return read_response(space_server.stdout, request_id)["result"]["items"]


prefix_cases = (
    ("\tstate = ", "LocalState.IDLE"),
    ("\tif state == ", "LocalState.IDLE"),
    ("\taccept_state( ", "LocalState.IDLE"),
    ("\taccept_pair(state, ", "LocalState.IDLE"),
    ("\tvar typed: ", "LocalState"),
)
for version, (suffix, expected) in enumerate(prefix_cases, start=1):
    items = request_space_completion(space_prelude + suffix, version, 180 + version)
    assert expected in {item["filterText"] for item in items}, (suffix, items)

ordinary_items = request_space_completion(space_prelude + "\tvar ", 6, 186)
assert not ordinary_items
repeated_items = request_space_completion(space_prelude + "\tif state ==  ", 7, 187)
assert not repeated_items
explicit_items = request_space_completion(space_prelude + "\tstate = ", 8, 188, trigger_kind=1)
assert "LocalState.IDLE" in {item["filterText"] for item in explicit_items}
stop_server(space_server)


# The optional TCP supervisor bridges Godot Tools' socket transport to an
# otherwise unchanged stdio session and remains available for reconnects.
with socket.socket() as port_probe:
    port_probe.bind(("127.0.0.1", 0))
    tcp_port = port_probe.getsockname()[1]

tcp_server = subprocess.Popen(
    [str(binary), "--tcp", str(tcp_port), "--space-prefix", "--api", str(root / "extension_api.json")],
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
)
try:
    with connect_tcp(tcp_port) as client:
        stream = client.makefile("rwb", buffering=0)
        stream.write(
            packet({"jsonrpc": "2.0", "id": 201, "method": "initialize", "params": {"rootUri": root.as_uri()}})
        )
        tcp_initialize = read_response(stream, 201)["result"]
        assert tcp_initialize["serverInfo"]["name"] == "gdscript-lsp"
        assert " " in tcp_initialize["capabilities"]["completionProvider"]["triggerCharacters"]
        # Exercise replies while the relay waits for the next request. Windows
        # sockets without WSA_FLAG_OVERLAPPED stalled here for hundreds of ms
        # per round trip (occasionally seconds), despite fast stdio handling.
        started = time.perf_counter()
        for request_id in range(300, 330):
            stream.write(packet({
                "jsonrpc": "2.0", "id": request_id,
                "method": "textDocument/documentSymbol",
                "params": {"textDocument": {"uri": uri}},
            }))
            assert "result" in read_response(stream, request_id)
        elapsed = time.perf_counter() - started
        assert elapsed < 3.0, f"30 local TCP round trips took {elapsed:.2f}s"
        source = (root / "consumer.gd").read_text()
        stream.write(
            packet(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didOpen",
                    "params": {
                        "textDocument": {
                            "uri": uri,
                            "languageId": "gdscript",
                            "version": 1,
                            "text": source,
                        }
                    },
                }
            )
        )
        stream.write(
            packet(
                {
                    "jsonrpc": "2.0",
                    "method": "textDocument/didChange",
                    "params": {
                        "textDocument": {"uri": uri, "version": 2},
                        "contentChanges": [{"text": source + "\n"}],
                    },
                }
            )
        )
        stream.write(
            packet(
                {
                    "jsonrpc": "2.0",
                    "id": 202,
                    "method": "textDocument/completion",
                    "params": {"textDocument": {"uri": uri}, "position": {"line": 6, "character": 7}},
                }
            )
        )
        stream.flush()
        tcp_completion = read_response(stream, 202)
        assert "own" in {item["filterText"] for item in tcp_completion["result"]["items"]}

        # A second client gets an independent child while the first session is
        # still active.
        with connect_tcp(tcp_port) as concurrent_client:
            concurrent_stream = concurrent_client.makefile("rwb", buffering=0)
            concurrent_stream.write(
                packet(
                    {
                        "jsonrpc": "2.0",
                        "id": 207,
                        "method": "initialize",
                        "params": {"rootUri": root.as_uri()},
                    }
                )
            )
            assert read_response(concurrent_stream, 207)["result"]["serverInfo"]["name"] == "gdscript-lsp"
            stop_tcp_session(concurrent_stream, 208)
            concurrent_stream.close()

        stop_tcp_session(stream, 203)
        stream.close()

    assert tcp_server.poll() is None
    with connect_tcp(tcp_port) as client:
        stream = client.makefile("rwb", buffering=0)
        stream.write(
            packet({"jsonrpc": "2.0", "id": 204, "method": "initialize", "params": {"rootUri": root.as_uri()}})
        )
        assert read_response(stream, 204)["result"]["serverInfo"]["name"] == "gdscript-lsp"
        stop_tcp_session(stream, 205)
        stream.close()

    # Stopping the supervisor also stops a currently connected session.
    with connect_tcp(tcp_port) as client:
        stream = client.makefile("rwb", buffering=0)
        stream.write(
            packet({"jsonrpc": "2.0", "id": 206, "method": "initialize", "params": {"rootUri": root.as_uri()}})
        )
        assert read_response(stream, 206)["result"]["serverInfo"]["name"] == "gdscript-lsp"
        # Consume the native API log that follows initialize, so only EOF remains.
        assert read_packet(stream, skip_logs=False)["method"] == "window/logMessage"
        tcp_server.terminate()
        assert tcp_server.wait(timeout=5) == (1 if os.name == "nt" else 0)
        client.settimeout(5)
        try:
            assert client.recv(1) == b""
        except ConnectionResetError:
            assert os.name == "nt"
        stream.close()
finally:
    if tcp_server.poll() is None:
        tcp_server.terminate()
        assert tcp_server.wait(timeout=5) == (1 if os.name == "nt" else 0)

for invalid_port in ("0", "65536", "not-a-port"):
    invalid = subprocess.run(
        [str(binary), "--tcp", invalid_port], capture_output=True, timeout=5, check=False
    )
    assert invalid.returncode == 2
    assert b"invalid TCP port" in invalid.stderr

missing_port = subprocess.run([str(binary), "--tcp"], capture_output=True, timeout=5, check=False)
assert missing_port.returncode == 2
assert b"--tcp requires one port" in missing_port.stderr

with socket.socket() as occupied:
    occupied.bind(("127.0.0.1", 0))
    occupied.listen()
    occupied_port = occupied.getsockname()[1]
    conflict = subprocess.run(
        [str(binary), "--tcp", str(occupied_port)], capture_output=True, timeout=5, check=False
    )
    assert conflict.returncode == 1
    assert b"could not bind" in conflict.stderr

# Same-name namespace aliases, utility completions, and await returns must also
# work through the serialized LSP surface with the bundled native API.
with tempfile.TemporaryDirectory(prefix="gdscript-lsp-regressions-") as temporary:
    regression_root = pathlib.Path(temporary).resolve()
    (regression_root / "project.godot").write_text(
        '[application]\nconfig/name="Regressions"\n[debug]\ngdscript/warnings/enable=false\n'
    )
    (regression_root / "util_r.gd").write_text('const UEngine = preload("res://u_engine.gd")\n')
    (regression_root / "u_engine.gd").write_text('static func get_editor_interface():\n    return null\n')
    regression_source = (
        'extends Node\n'
        'const UtilR = preload("res://util_r.gd")\n'
        'const UEngine = UtilR.UEngine\n'
        'signal finished(value: int)\n'
        'func test(value: Object) -> bool:\n'
        '    return is_instance_valid(value)\n'
        'func wait_value():\n'
        '    return await finished\n'
    )
    regression_script = regression_root / "main.gd"
    regression_script.write_text(regression_source)
    regression_document = {"uri": regression_script.as_uri()}
    regression_requests = [
        {"id": 1, "method": "initialize", "params": {"rootUri": regression_root.as_uri()}},
        {"id": 2, "method": "textDocument/completion", "params": {
            "textDocument": regression_document, "position": {"line": 2, "character": len("const UEngine = UtilR.")}}},
        {"id": 3, "method": "textDocument/completion", "params": {
            "textDocument": regression_document, "position": {"line": 5, "character": len("    return is_instance_valid")}}},
        {"id": 4, "method": "textDocument/signatureHelp", "params": {
            "textDocument": regression_document, "position": {"line": 5, "character": len("    return is_instance_valid(")}}},
        {"id": 5, "method": "textDocument/diagnostic", "params": {"textDocument": regression_document}},
        {"id": 6, "method": "gdscript/resolveType", "params": {
            "textDocument": regression_document, "position": {"line": 7, "character": 4}, "expression": "await finished"}},
        {"id": 7, "method": "gdscript/resolveType", "params": {
            "textDocument": regression_document, "position": {"line": 7, "character": 4}, "expression": "wait_value()"}},
        {"id": 8, "method": "shutdown", "params": {}},
        {"method": "exit", "params": {}},
    ]
    regression_run = subprocess.run(
        [str(binary), "--api", str(pathlib.Path("data/godot-4.6-extension-api.json").resolve())],
        input=b"".join(packet({"jsonrpc": "2.0", **request}) for request in regression_requests),
        capture_output=True, timeout=20, check=True,
    )
    regression_stream = io.BytesIO(regression_run.stdout)
    regression_responses = {}
    while regression_stream.tell() < len(regression_run.stdout):
        response = read_packet(regression_stream)
        if "id" in response:
            regression_responses[response["id"]] = response
    assert "UEngine" in {item["filterText"] for item in regression_responses[2]["result"]["items"]}
    utility = next(item for item in regression_responses[3]["result"]["items"] if item["filterText"] == "is_instance_valid")
    # The call already has a parenthesis after the identifier at this caret.
    assert utility["insertText"] == "is_instance_valid"
    assert utility["data"]["gdscriptLsp"]["symbolId"] == "utility:is_instance_valid"
    assert "is_instance_valid(instance: Variant)" in regression_responses[4]["result"]["signatures"][0]["label"]
    assert regression_responses[5]["result"]["items"] == [], regression_responses[5]
    assert regression_responses[6]["result"]["name"] == "int", regression_responses[6]
    assert regression_responses[7]["result"]["name"] == "int", regression_responses[7]

# Without --api, the bundled API is chosen by the project's config/features
# version. Run against an installed package, this also checks share/gdscript-lsp.
bundled_apis = sorted(pathlib.Path("data").glob("godot-*-extension-api.json"))
assert bundled_apis, "No bundled Godot API metadata in data/"
for snapshot in bundled_apis:
    minor = snapshot.name.split("-")[1]
    with tempfile.TemporaryDirectory(prefix="gdscript-lsp-api-selection-") as temporary:
        selection_root = pathlib.Path(temporary).resolve()
        (selection_root / "project.godot").write_text(
            f'[application]\nconfig/features=PackedStringArray("{minor}", "Forward Plus")\n', encoding="utf-8")
        (selection_root / "main.gd").write_text("extends Node\n", encoding="utf-8")
        environment = os.environ.copy()
        environment.pop("GDSCRIPT_LSP_API", None)
        server = subprocess.Popen(
            [str(binary)], cwd=outside_root, env=environment,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        try:
            server.stdin.write(packet({"jsonrpc": "2.0", "id": 104, "method": "initialize",
                                       "params": {"rootUri": selection_root.as_uri()}}))
            server.stdin.flush()
            assert read_packet(server.stdout)["result"]["serverInfo"]["name"] == "gdscript-lsp"
            selection_log = read_packet(server.stdout, skip_logs=False)
            assert selection_log["method"] == "window/logMessage", selection_log
            expected = f"Godot {minor} project: using bundled Godot {minor} API"
            assert expected in selection_log["params"]["message"], selection_log
        finally:
            stop_server(server)

print("lsp smoke test passed")
