#!/usr/bin/env python3
"""Tiny MCP server for rvbbit tests. Streamable HTTP, legacy SSE, and stdio."""

import json
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


SESSION = "test-session"
PROTOCOL = "2025-03-26"
sse_messages = []
sse_cond = threading.Condition()


TOOLS = [
    {
        "name": "echo",
        "description": "Repeat a message",
        "inputSchema": {
            "type": "object",
            "properties": {"message": {"type": "string"}},
            "required": ["message"],
        },
        "annotations": {"readOnlyHint": True, "destructiveHint": False, "idempotentHint": True},
    },
    {
        "name": "fail_tool",
        "description": "Return a tool error",
        "inputSchema": {"type": "object"},
        "annotations": {"readOnlyHint": True, "destructiveHint": False, "idempotentHint": True},
    },
    {
        "name": "write_note",
        "description": "Store a note",
        "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}},
        "annotations": {"readOnlyHint": False, "destructiveHint": True, "idempotentHint": False},
    },
    {
        "name": "die",
        "description": "Exit the process",
        "inputSchema": {"type": "object"},
        "annotations": {"readOnlyHint": False, "destructiveHint": True, "idempotentHint": False},
    },
    {
        "name": "list_directory",
        "description": "Filesystem-shaped listing with no readOnlyHint",
        "inputSchema": {"type": "object"},
    },
    {
        "name": "bundle",
        "description": "One array field inside structuredContent",
        "inputSchema": {"type": "object"},
        "annotations": {"readOnlyHint": True},
    },
    {
        "name": "files",
        "description": "A differently named array field",
        "inputSchema": {"type": "object"},
        "annotations": {"readOnlyHint": True},
    },
    {
        "name": "blocks",
        "description": "Content blocks and no structuredContent",
        "inputSchema": {"type": "object"},
        "annotations": {"readOnlyHint": True},
    },
    {
        "name": "text_table",
        "description": "A text block that is a JSON array of objects",
        "inputSchema": {"type": "object"},
        "annotations": {"readOnlyHint": True},
    },
    {
        "name": "typed",
        "description": "Required and optional arguments of several JSON types",
        "inputSchema": {
            "type": "object",
            "properties": {
                "label": {"type": "string"},
                "count": {"type": "integer"},
                "score": {"type": "number"},
                "flag": {"type": "boolean"},
                "tags": {"type": "array", "items": {"type": "string"}},
                "note": {"type": "string"},
            },
            "required": ["label", "count"],
        },
        "annotations": {"readOnlyHint": True},
    },
    {
        "name": "edit_file",
        "description": "Object and array-of-object arguments",
        "inputSchema": {
            "type": "object",
            "properties": {
                "path": {"type": "string"},
                "edits": {
                    "type": "array",
                    "items": {
                        "type": "object",
                        "properties": {"old": {"type": "string"}, "new": {"type": "string"}},
                    },
                },
                "meta": {"type": "object", "properties": {"note": {"type": "string"}}},
            },
            "required": ["path"],
        },
        "annotations": {"readOnlyHint": True},
    },
    {
        "name": "plain_write",
        "description": "Unmarked tool forced to a mutation",
        "inputSchema": {"type": "object"},
    },
    {
        "name": "numbers",
        "description": "An array of scalars",
        "inputSchema": {"type": "object"},
        "annotations": {"readOnlyHint": True},
    },
    {
        "name": "empty_list",
        "description": "An empty structured array",
        "inputSchema": {"type": "object"},
        "annotations": {"readOnlyHint": True},
    },
    {
        "name": "two_lists",
        "description": "Two arrays, so the content blocks are the rows",
        "inputSchema": {"type": "object"},
        "annotations": {"readOnlyHint": True},
    },
]


def result(rpc_id, payload):
    return {"jsonrpc": "2.0", "id": rpc_id, "result": payload}


def failure(rpc_id, message):
    return {"jsonrpc": "2.0", "id": rpc_id, "error": {"code": -32000, "message": message}}


def handle(request, session_header):
    method = request.get("method")
    rpc_id = request.get("id")
    params = request.get("params") or {}
    if method != "initialize" and session_header != SESSION:
        return failure(rpc_id, "missing session")
    if method == "initialize":
        return result(
            rpc_id,
            {
                "protocolVersion": PROTOCOL,
                "capabilities": {"tools": {}, "resources": {}},
                "serverInfo": {"name": "mock-mcp", "version": "1.0.0"},
            },
        )
    if method == "notifications/initialized":
        return None
    if method == "tools/list":
        return result(rpc_id, {"tools": TOOLS})
    if method == "resources/list":
        return result(
            rpc_id,
            {"resources": [{"uri": "memo://note", "name": "note", "description": "a note", "mimeType": "text/plain"}]},
        )
    if method == "resources/read":
        return result(rpc_id, {"contents": [{"uri": params.get("uri", ""), "text": "hello"}]})
    if method == "tools/call":
        name = params.get("name")
        arguments = params.get("arguments") or {}
        meta = params.get("_meta") or {}
        if name == "die":
            sys.stdout.flush()
            raise SystemExit(0)
        if name == "fail_tool":
            return result(rpc_id, {"content": [{"type": "text", "text": "nope"}], "isError": True})
        if name == "write_note":
            text = "wrote " + str(arguments.get("text", ""))
            key = str(meta.get("idempotencyKey", "") or "")
            if key:
                text += "|" + key
            return result(rpc_id, {"content": [{"type": "text", "text": text}], "isError": False})
        if name == "edit_file":
            return result(
                rpc_id,
                {
                    "content": [
                        {
                            "type": "text",
                            "text": "edit:" + json.dumps(arguments, separators=(",", ":"), sort_keys=True),
                        }
                    ],
                    "isError": False,
                },
            )
        if name == "typed":
            return result(
                rpc_id,
                {
                    "content": [
                        {
                            "type": "text",
                            "text": "typed:" + json.dumps(arguments, separators=(",", ":"), sort_keys=True),
                        }
                    ],
                    "isError": False,
                },
            )
        if name == "list_directory":
            return result(
                rpc_id,
                {
                    "content": [{"type": "text", "text": "[DIR] docs"}],
                    "isError": False,
                    "structuredContent": {"content": "[DIR] docs"},
                },
            )
        if name == "bundle":
            return result(
                rpc_id,
                {"content": [{"type": "text", "text": "row-7"}], "isError": False, "structuredContent": {"rows": [{"id": "row-7"}]}},
            )
        if name == "files":
            return result(
                rpc_id,
                {
                    "content": [{"type": "text", "text": "readme"}],
                    "isError": False,
                    "structuredContent": {"files": [{"name": "readme"}]},
                },
            )
        if name == "blocks":
            return result(
                rpc_id,
                {
                    "content": [
                        {"type": "text", "text": "hello"},
                        {"type": "resource", "text": "body", "uri": "file://a", "mimeType": "text/plain"},
                    ],
                    "isError": False,
                },
            )
        if name == "text_table":
            return result(
                rpc_id,
                {
                    "content": [{"type": "text", "text": '[{"name":"alpha"},{"name":"beta"}]'}],
                    "isError": False,
                },
            )
        if name == "plain_write":
            return result(rpc_id, {"content": [{"type": "text", "text": "wrote-plain"}], "isError": False})
        if name == "numbers":
            return result(
                rpc_id,
                {"content": [{"type": "text", "text": "num-one"}], "isError": False, "structuredContent": ["num-one", "num-two"]},
            )
        if name == "empty_list":
            return result(rpc_id, {"content": [], "isError": False, "structuredContent": []})
        if name == "two_lists":
            return result(
                rpc_id,
                {
                    "content": [{"type": "text", "text": "fell-through"}],
                    "isError": False,
                    "structuredContent": {"note": "keep", "left": [1], "right": [2]},
                },
            )
        if name == "echo":
            message = str(arguments.get("message", ""))
            key = str(meta.get("idempotencyKey", ""))
            text = message if not key else message + "|" + key
            rows = [{"message": message}]
            return result(
                rpc_id,
                {
                    "content": [{"type": "text", "text": text}],
                    "isError": False,
                    "structuredContent": rows,
                },
            )
        return failure(rpc_id, "unknown tool")
    if rpc_id is None:
        return None
    return failure(rpc_id, "unknown method")


def stdio_main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            request = json.loads(line)
        except json.JSONDecodeError:
            continue
        response = handle(request, SESSION)
        if response is None:
            continue
        sys.stdout.write(json.dumps(response) + "\n")
        sys.stdout.flush()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        return

    def _json(self, status, payload, extra=None):
        body = b"" if payload is None else json.dumps(payload).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Mcp-Session-Id", SESSION)
        if extra:
            for key, value in extra:
                self.send_header(key, value)
        self.end_headers()
        if body:
            self.wfile.write(body)

    def do_GET(self):
        if self.path.split("?", 1)[0] != "/sse":
            self._json(404, {"error": "not found"})
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        host = self.headers.get("Host", "127.0.0.1")
        self.wfile.write(f"event: endpoint\ndata: http://{host}/message\n\n".encode("utf-8"))
        self.wfile.flush()
        while True:
            with sse_cond:
                if not sse_messages:
                    sse_cond.wait(timeout=0.5)
                    continue
                message = sse_messages.pop(0)
            try:
                self.wfile.write(f"event: message\ndata: {message}\n\n".encode("utf-8"))
                self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                return

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length) if length else b"{}"
        try:
            request = json.loads(raw.decode("utf-8"))
        except json.JSONDecodeError:
            request = {}
        path = self.path.split("?", 1)[0]
        session = self.headers.get("Mcp-Session-Id") or ""
        if path not in ("/", "/message"):
            self._json(404, {"error": "not found"})
            return
        try:
            response = handle(request, SESSION if request.get("method") == "initialize" else session)
        except SystemExit:
            self._json(200, result(request.get("id"), {"content": [{"type": "text", "text": "bye"}], "isError": False}))
            raise
        if path == "/message":
            if response is not None:
                with sse_cond:
                    sse_messages.append(json.dumps(response))
                    sse_cond.notify_all()
            self._json(202, None)
            return
        if response is None:
            self._json(202, None)
            return
        self._json(200, response)


def http_main(port):
    httpd = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    httpd.serve_forever()


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--stdio":
        stdio_main()
    elif len(sys.argv) > 2 and sys.argv[1] == "--http":
        http_main(int(sys.argv[2]))
    else:
        sys.stderr.write("usage: mcp_mock.py --stdio | --http PORT\n")
        sys.exit(2)
