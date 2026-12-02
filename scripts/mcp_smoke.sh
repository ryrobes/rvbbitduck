#!/usr/bin/env bash
# MCP phase 1 against a local HTTP server and a stdio subprocess. No network, no API key.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DUCKDB="${DUCKDB:-$ROOT/build/release/duckdb}"
if [ ! -x "$DUCKDB" ]; then
  echo "build the extension first ($DUCKDB is missing)" >&2
  exit 1
fi
PYTHON="$(readlink -f "$(command -v python3)")"
MOCK="$ROOT/scripts/mcp_mock.py"
PORT=8767
SERVER_PID=""
trap '[ -n "$SERVER_PID" ] && kill "$SERVER_PID" 2>/dev/null || true' EXIT
python3 "$MOCK" --http "$PORT" &
SERVER_PID=$!
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
  if curl -sf -o /dev/null -X POST "http://127.0.0.1:${PORT}/" \
    -H 'Content-Type: application/json' \
    -d '{"jsonrpc":"2.0","id":"0","method":"initialize","params":{}}'; then
    break
  fi
  sleep 0.1
done
curl -sf -o /dev/null -X POST "http://127.0.0.1:${PORT}/" \
  -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":"0","method":"initialize","params":{}}'

run_sql() {
  "$DUCKDB" -unsigned -no-agent -c "$1"
}

echo "streamable HTTP: initialize, tools, read, mutate, isError, session, cache, ledger, policy"
HTTP_OUT="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
CREATE SECRET gh (
    TYPE rvbbit_mcp,
    TRANSPORT 'http',
    URL 'http://127.0.0.1:${PORT}/',
    TOKEN 'sk-mcp-secret'
);
SELECT rvbbit.mcp_attach('gh', 'gh') AS attached;
SELECT (rvbbit.mcp_probe('gh')).protocol AS protocol;
SELECT (rvbbit.mcp_probe('gh')).tool_count AS tools;
SELECT transport FROM rvbbit.mcp_servers() WHERE name = 'gh';
SELECT read_only FROM rvbbit.mcp_tools('gh') WHERE name = 'echo';
SELECT read_only FROM rvbbit.mcp_tools('gh') WHERE name = 'write_note';
SELECT uri FROM rvbbit.mcp_resources('gh');
SELECT rvbbit.mcp_text('gh', 'echo', '{\"message\":\"hi\"}') AS echo_text;
SELECT rvbbit.mcp_text('gh', 'echo', '{\"message\":\"hi\"}', 'idem-1') AS echo_key;
SELECT message FROM rvbbit.mcp_rows('gh', 'echo', '{\"message\":\"row\"}');
SELECT contains(rvbbit.mcp_call('gh', 'fail_tool', '{}'), '\"isError\":true') AS tool_error;
SELECT rvbbit.ledger_reset();
SELECT rvbbit.mcp_text('gh', 'write_note', '{\"text\":\"one\"}') AS wrote;
SELECT count(*) FROM rvbbit.mcp_calls() WHERE tool = 'write_note' AND NOT cache_hit AND mode = 'mutate';
SELECT count(*) FROM rvbbit.ledger() WHERE kind = 'mcp' AND provider = 'gh';
SELECT count(*) FROM rvbbit.http_log()
WHERE position('sk-mcp-secret' IN url) > 0 OR position('sk-mcp-secret' IN body) > 0;
SELECT count(*) FROM rvbbit.mcp_calls()
WHERE position('sk-mcp-secret' IN transport_error) > 0 OR position('sk-mcp-secret' IN idempotency_key) > 0;
SELECT count(*) FROM rvbbit.ledger()
WHERE position('sk-mcp-secret' IN endpoint) > 0 OR position('sk-mcp-secret' IN model) > 0;
SET rvbbit_mcp_policy='{\"default\":\"deny\",\"read\":{\"gh\":[\"echo\"]},\"mutate\":{\"gh\":[]}}';
SELECT rvbbit.mcp_text('gh', 'echo', '{\"message\":\"still\"}') AS still_read;
")"
echo "$HTTP_OUT"
python3 - "$HTTP_OUT" <<'PY'
import sys
text = sys.argv[1]
need = [
    "2025-03-26",
    "http",
    "memo://note",
    "hi",
    "hi|idem-1",
    "row",
    "true",
    "wrote one",
    "still",
]
for token in need:
    if token not in text:
        raise SystemExit(f"missing {token!r}\n{text}")
if "sk-mcp-secret" in text:
    raise SystemExit("token leaked\n" + text)
print("http mcp ok")
PY

echo "mutation denied by policy"
set +e
DENIED="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
SET rvbbit_mcp_policy='{\"default\":\"deny\",\"read\":{\"gh\":[\"echo\"]},\"mutate\":{\"gh\":[]}}';
SELECT rvbbit.mcp_call('gh', 'write_note', '{\"text\":\"nope\"}');
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "policy allowed a mutation:" >&2
  echo "$DENIED" >&2
  exit 1
fi
echo "$DENIED" | grep -q "policy denies" || {
  echo "policy error was not clear:" >&2
  echo "$DENIED" >&2
  exit 1
}

echo "mutation cap"
set +e
CAPPED="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET rvbbit_mcp_max_mutations=1;
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
SELECT rvbbit.mcp_text('gh', 'write_note', '{\"text\":\"' || i || '\"}') FROM range(2) t(i);
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "mutation cap did not fire:" >&2
  echo "$CAPPED" >&2
  exit 1
fi
echo "$CAPPED" | grep -q "mutation cap" || {
  echo "cap error was not clear:" >&2
  echo "$CAPPED" >&2
  exit 1
}

echo "mutation inside a transaction"
set +e
TXN="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
BEGIN;
SELECT rvbbit.mcp_call('gh', 'write_note', '{\"text\":\"x\"}');
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "transaction allowed a mutation:" >&2
  echo "$TXN" >&2
  exit 1
fi
echo "$TXN" | grep -q "explicit transaction" || {
  echo "transaction error was not clear:" >&2
  echo "$TXN" >&2
  exit 1
}

echo "read inside a transaction still works"
TXN_READ="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
BEGIN;
SELECT rvbbit.mcp_text('gh', 'echo', '{\"message\":\"in-txn\"}') AS echo_text;
COMMIT;
")"
echo "$TXN_READ" | grep -q "in-txn"

echo "second read is cached"
CACHE="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
SELECT rvbbit.mcp_text('gh', 'echo', '{\"message\":\"cached\"}');
SELECT rvbbit.mcp_text('gh', 'echo', '{\"message\":\"cached\"}');
SELECT count(*) FROM rvbbit.mcp_calls() WHERE tool = 'echo' AND cache_hit;
")"
echo "$CACHE" | grep -q $'1'

echo "legacy SSE initialize and read"
SSE="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET rvbbit_tls_verify=false;
CREATE SECRET sse_srv (
    TYPE rvbbit_mcp,
    TRANSPORT 'sse',
    URL 'http://127.0.0.1:${PORT}/sse',
    TOKEN 'sk-mcp-secret'
);
SELECT rvbbit.mcp_attach('sse1', 'sse_srv') AS attached;
SELECT rvbbit.mcp_text('sse1', 'echo', '{\"message\":\"sse\"}') AS echo_text;
")"
echo "$SSE" | grep -q "sse"

echo "stdio allow-list deny, crash restart, and external access"
set +e
DENIED_CMD="$(run_sql "
LOAD rvbbit;
CREATE SECRET fs (TYPE rvbbit_mcp, TRANSPORT 'stdio', COMMAND '${PYTHON}', ARGS ['${MOCK}', '--stdio']);
SELECT rvbbit.mcp_attach('fs', 'fs');
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "stdio ran without an allow-list:" >&2
  echo "$DENIED_CMD" >&2
  exit 1
fi
echo "$DENIED_CMD" | grep -q "allowed_commands"

STDIO="$(run_sql "
LOAD rvbbit;
SET rvbbit_mcp_allowed_commands='${PYTHON}';
CREATE SECRET fs (TYPE rvbbit_mcp, TRANSPORT 'stdio', COMMAND '${PYTHON}', ARGS ['${MOCK}', '--stdio'], ENV '{\"MCP_TEST\":\"1\"}');
SELECT rvbbit.mcp_attach('fs', 'fs') AS attached;
SELECT rvbbit.mcp_text('fs', 'echo', '{\"message\":\"pipe\"}') AS echo_text;
")"
echo "$STDIO" | grep -q "pipe"

set +e
DIED="$(run_sql "
LOAD rvbbit;
SET rvbbit_mcp_allowed_commands='${PYTHON}';
CREATE SECRET fs (TYPE rvbbit_mcp, TRANSPORT 'stdio', COMMAND '${PYTHON}', ARGS ['${MOCK}', '--stdio']);
SELECT rvbbit.mcp_attach('fs', 'fs');
SELECT rvbbit.mcp_call('fs', 'die', '{}');
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "stdio crash was not reported:" >&2
  echo "$DIED" >&2
  exit 1
fi
echo "$DIED" | grep -q "exited"

RESTART="$(run_sql "
LOAD rvbbit;
SET rvbbit_mcp_allowed_commands='${PYTHON}';
CREATE SECRET fs (TYPE rvbbit_mcp, TRANSPORT 'stdio', COMMAND '${PYTHON}', ARGS ['${MOCK}', '--stdio']);
SELECT rvbbit.mcp_attach('fs', 'fs');
SELECT rvbbit.mcp_text('fs', 'echo', '{\"message\":\"again\"}') AS echo_text;
")"
echo "$RESTART" | grep -q "again"

CACHE_DB="$(mktemp /tmp/rvbbit-mcp-XXXXXX.duckdb)"
rm -f "$CACHE_DB" "$CACHE_DB.wal"
run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET rvbbit_cache_path='${CACHE_DB}';
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('kept', 'gh');
" >/dev/null
PERSIST="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET rvbbit_cache_path='${CACHE_DB}';
SELECT name || '|' || secret_name || '|' || connected::VARCHAR FROM rvbbit.mcp_servers() WHERE name = 'kept';
")"
echo "$PERSIST" | grep -q "kept|gh|false"
if grep -a -q "sk-mcp-secret" "$CACHE_DB"; then
  echo "cache file stored the MCP token" >&2
  exit 1
fi
rm -f "$CACHE_DB" "$CACHE_DB.wal"
echo "attachment persisted without the secret"

set +e
EXTERNAL="$(run_sql "
LOAD rvbbit;
SET enable_external_access=false;
SELECT rvbbit.mcp_attach('x', 'missing');
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "external access did not block MCP:" >&2
  echo "$EXTERNAL" >&2
  exit 1
fi
echo "$EXTERNAL" | grep -q "enable_external_access"

LOCKED="$(run_sql "
LOAD rvbbit;
SET rvbbit_mcp_max_mutations=1;
SET lock_configuration=true;
" 2>&1 || true)"
set +e
LOCKED2="$(run_sql "
LOAD rvbbit;
SET rvbbit_mcp_max_mutations=1;
SET lock_configuration=true;
SET rvbbit_mcp_max_mutations=9;
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "lock_configuration did not freeze the MCP setting:" >&2
  echo "$LOCKED2" >&2
  exit 1
fi
echo "$LOCKED2" | grep -q "locked"
set +e
LOCKED_READ="$(run_sql "
LOAD rvbbit;
SET rvbbit_mcp_read_tools='{\"gh\":[\"read_*\"]}';
SET lock_configuration=true;
SET rvbbit_mcp_read_tools='{}';
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "lock_configuration did not freeze rvbbit_mcp_read_tools:" >&2
  echo "$LOCKED_READ" >&2
  exit 1
fi
echo "$LOCKED_READ" | grep -q "locked"

echo "unmarked tools are mutations until listed"
set +e
UNMARKED="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
SELECT mode || '|' || source FROM rvbbit.mcp_tools('gh') WHERE name = 'list_directory';
SELECT * FROM rvbbit.mcp_rows('gh', 'list_directory', '{}');
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "unmarked list_directory was treated as a read:" >&2
  echo "$UNMARKED" >&2
  exit 1
fi
echo "$UNMARKED" | grep -q "mutate|default"
echo "$UNMARKED" | grep -q "READ_TOOLS"

echo "row shapes, secret globs, and the session read override"
SHAPES="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
CREATE SECRET shapes (
    TYPE rvbbit_mcp,
    TRANSPORT 'http',
    URL 'http://127.0.0.1:${PORT}/',
    TOKEN 'sk-mcp-secret',
    READ_TOOLS 'list_*,no_hint',
    MUTATE_TOOLS 'echo,plain_write'
);
SELECT rvbbit.mcp_attach('shapes', 'shapes');
SELECT content FROM rvbbit.mcp_rows('shapes', 'list_directory', '{}');
SELECT id FROM rvbbit.mcp_rows('shapes', 'bundle', '{}');
SELECT name FROM rvbbit.mcp_rows('shapes', 'files', '{}');
SELECT idx || '|' || type || '|' || text || '|' || coalesce(mime_type, '') || '|' || coalesce(uri, '')
FROM rvbbit.mcp_rows('shapes', 'blocks', '{}')
ORDER BY idx;
SELECT name FROM rvbbit.mcp_rows('shapes', 'text_table', '{}') ORDER BY name;
SELECT value FROM rvbbit.mcp_rows('shapes', 'numbers', '{}') ORDER BY value;
SELECT 'empty-rows:' || count(*)::VARCHAR FROM rvbbit.mcp_rows('shapes', 'empty_list', '{}');
SELECT text FROM rvbbit.mcp_rows('shapes', 'two_lists', '{}');
CREATE SECRET listed (
    TYPE rvbbit_mcp,
    TRANSPORT 'http',
    URL 'http://127.0.0.1:${PORT}/',
    READ_TOOLS ['list_*']
);
SELECT rvbbit.mcp_attach('listed', 'listed');
SELECT 'listed-mode:' || mode || '|' || source FROM rvbbit.mcp_tools('listed') WHERE name = 'list_directory';
SELECT name || '|' || mode || '|' || source
FROM rvbbit.mcp_tools('shapes')
WHERE name IN ('echo', 'write_note', 'list_directory', 'plain_write')
ORDER BY name;
SET rvbbit_mcp_read_tools='{\"shapes\":[\"plain_write\"]}';
SELECT mode || '|' || source FROM rvbbit.mcp_tools('shapes') WHERE name = 'plain_write';
SELECT rvbbit.mcp_text('shapes', 'plain_write', '{}');
SELECT rvbbit.mcp_text('shapes', 'plain_write', '{}');
SELECT 'plain-cache:' || count(*)::VARCHAR FROM rvbbit.mcp_calls() WHERE tool = 'plain_write' AND cache_hit;
SET rvbbit_mcp_read_tools='{\"other\":[\"plain_write\"],\"*\":[\"echo\"]}';
SELECT 'star-echo:' || mode || '|' || source FROM rvbbit.mcp_tools('shapes') WHERE name = 'echo';
SELECT 'star-plain:' || mode || '|' || source FROM rvbbit.mcp_tools('shapes') WHERE name = 'plain_write';
")"
echo "$SHAPES"
python3 - "$SHAPES" <<'PY'
import sys
text = sys.argv[1]
need = [
    "[DIR] docs",
    "row-7",
    "readme",
    "0|text|hello||",
    "1|resource|body|text/plain|file://a",
    "alpha",
    "beta",
    "num-one",
    "num-two",
    "empty-rows:0",
    "fell-through",
    "listed-mode:read|secret",
    "echo|mutate|secret",
    "list_directory|read|secret",
    "plain_write|mutate|secret",
    "write_note|mutate|hint",
    "read|setting",
    "wrote-plain",
    "plain-cache:1",
    "star-echo:read|setting",
    "star-plain:mutate|secret",
]
for token in need:
    if token not in text:
        raise SystemExit(f"missing {token!r}\n{text}")
print("row shapes ok")
PY

echo "grammar is off until the extension is named"
set +e
GRAMMAR_OFF="$(run_sql "
LOAD rvbbit;
SELECT * FROM MCP missing.echo();
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "FROM MCP parsed while the grammar was off:" >&2
  echo "$GRAMMAR_OFF" >&2
  exit 1
fi
echo "$GRAMMAR_OFF" | grep -q "active_grammar_extensions"
PLAIN="$(run_sql "LOAD rvbbit; SELEKT 1;" 2>&1 || true)"
echo "$PLAIN" | grep -q "syntax error"
if echo "$PLAIN" | grep -q "active_grammar_extensions"; then
  echo "unrelated syntax error mentioned the MCP grammar:" >&2
  echo "$PLAIN" >&2
  exit 1
fi

echo "wrap, grammar, joins, and CALL MCP"
PHASE2="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET active_grammar_extensions=['rvbbit'];
CREATE SECRET gh (
    TYPE rvbbit_mcp,
    TRANSPORT 'http',
    URL 'http://127.0.0.1:${PORT}/',
    TOKEN 'sk-mcp-secret'
);
SELECT rvbbit.mcp_attach('gh', 'gh');
SELECT kind || '|' || name || '|' || arguments
FROM rvbbit.mcp_wrap('gh')
WHERE name = 'typed' AND kind = 'scalar';
SELECT mcp_gh.typed('hello', 3) AS short_typed;
SELECT mcp_gh.typed('hello', 3, score := 1.5, flag := true, tags := ['a','b']) AS full_typed;
SELECT message FROM mcp_gh.echo('row') AS echoed;
LOAD json;
SELECT mcp_gh.edit_file('readme', edits := '[{\"old\":\"a\",\"new\":\"b\"}]'::JSON, meta := json_object('note', 'n')) AS edited;
SELECT 'edit-sig:' || arguments FROM rvbbit.mcp_wrap('gh', 'edit_file') WHERE kind = 'scalar';
SELECT 'wrap-struct:' || (mcp_gh.write_note('wrap')).is_error::VARCHAR;
SELECT 'wrap-table:' || is_error::VARCHAR FROM mcp_gh.write_note('wrap-table');
SELECT message FROM MCP mcp_gh.echo(message := 'schema-alias');
SELECT message FROM MCP gh.echo(message := 'gram') AS named_grammar;
SELECT message FROM MCP gh.echo('{\"message\":\"pos\"}') AS positional_grammar;
CREATE TABLE msgs(body VARCHAR);
INSERT INTO msgs VALUES ('hi'), ('yo');
SELECT m.body || '|' || e.message
FROM msgs m
JOIN MCP gh.echo(message := 'hi') e ON e.message = m.body;
CALL MCP gh.write_note(text := 'one') WITH IDEMPOTENCY 'idem-9';
CALL MCP gh.write_note(text := 'two', idempotency_key := 'idem-2');
SELECT idempotency_key FROM rvbbit.mcp_calls() WHERE tool = 'write_note' ORDER BY seq;
SELECT kind FROM rvbbit.mcp_unwrap('gh') WHERE name = 'echo' ORDER BY kind;
SELECT * FROM rvbbit.mcp_wrap('gh', 'echo');
SELECT mcp_gh.echo('again') AS rewrapped;
")"
echo "$PHASE2"
python3 - "$PHASE2" <<'PY'
import sys
text = sys.argv[1]
need = [
    "label VARCHAR, count BIGINT, score DOUBLE := NULL, flag BOOLEAN := NULL, tags VARCHAR[] := NULL, note VARCHAR := NULL",
    'typed:{"count":3,"label":"hello"}',
    'typed:{"count":3,"flag":true,"label":"hello","score":1.5,"tags":["a","b"]}',
    "row",
    "edit-sig:path VARCHAR, edits JSON := NULL, meta JSON := NULL",
    'edit:{"edits":[{"new":"b","old":"a"}],"meta":{"note":"n"},"path":"readme"}',
    "wrap-struct:false",
    "wrap-table:false",
    "schema-alias",
    "gram",
    "pos",
    "hi|hi",
    "idem-9",
    "idem-2",
    "again",
    '"isError":false',
]
for token in need:
    if token not in text:
        raise SystemExit(f"missing {token!r}\n{text}")
print("phase 2 ok")
PY

set +e
LATERAL="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET active_grammar_extensions=['rvbbit'];
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
CREATE TABLE msgs(body VARCHAR);
INSERT INTO msgs VALUES ('hi');
SELECT * FROM msgs m, LATERAL MCP gh.echo(message := m.body) e;
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "lateral column reference was accepted:" >&2
  echo "$LATERAL" >&2
  exit 1
fi
echo "$LATERAL" | grep -q "does not support lateral"

set +e
UNKNOWN="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET active_grammar_extensions=['rvbbit'];
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
SELECT * FROM MCP gh.missing_tool();
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "unknown tool was accepted:" >&2
  echo "$UNKNOWN" >&2
  exit 1
fi
echo "$UNKNOWN" | grep -q "unknown MCP tool"

set +e
POLICY="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET active_grammar_extensions=['rvbbit'];
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
SELECT * FROM rvbbit.mcp_wrap('gh', 'echo');
SELECT * FROM rvbbit.mcp_wrap('gh', 'write_note');
SET rvbbit_mcp_policy='{\"default\":\"deny\",\"read\":{\"gh\":[\"typed\"]},\"mutate\":{\"gh\":[]}}';
SELECT mcp_gh.echo('nope');
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "policy allowed a wrapped read:" >&2
  echo "$POLICY" >&2
  exit 1
fi
echo "$POLICY" | grep -q "policy denies"

set +e
POLICY_GRAMMAR="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET active_grammar_extensions=['rvbbit'];
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
SET rvbbit_mcp_policy='{\"default\":\"deny\",\"read\":{\"gh\":[]},\"mutate\":{\"gh\":[]}}';
CALL MCP gh.write_note(text := 'nope');
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "policy allowed CALL MCP:" >&2
  echo "$POLICY_GRAMMAR" >&2
  exit 1
fi
echo "$POLICY_GRAMMAR" | grep -q "policy denies"

set +e
POLICY_FROM="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET active_grammar_extensions=['rvbbit'];
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
SET rvbbit_mcp_policy='{\"default\":\"deny\",\"read\":{\"gh\":[]},\"mutate\":{\"gh\":[]}}';
SELECT * FROM MCP gh.echo(message := 'nope');
" 2>&1)"
STATUS=$?
set -e
if [ "$STATUS" -eq 0 ]; then
  echo "policy allowed FROM MCP:" >&2
  echo "$POLICY_FROM" >&2
  exit 1
fi
echo "$POLICY_FROM" | grep -q "policy denies"

echo "stdio wrap"
STDIO_WRAP="$(run_sql "
LOAD rvbbit;
SET rvbbit_mcp_allowed_commands='${PYTHON}';
CREATE SECRET fs (TYPE rvbbit_mcp, TRANSPORT 'stdio', COMMAND '${PYTHON}', ARGS ['${MOCK}', '--stdio']);
SELECT rvbbit.mcp_attach('fs', 'fs');
SELECT * FROM rvbbit.mcp_wrap('fs', 'echo');
SELECT mcp_fs.echo('stdio-wrap') AS echoed;
")"
echo "$STDIO_WRAP" | grep -q "stdio-wrap"

echo "unwrap scalar and schema := attach name"
NAMED="$(run_sql "
LOAD rvbbit;
SET rvbbit_ignore_env=true;
SET active_grammar_extensions=['rvbbit'];
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'http://127.0.0.1:${PORT}/', TOKEN 'sk-mcp-secret');
SELECT rvbbit.mcp_attach('gh', 'gh');
SELECT * FROM rvbbit.mcp_wrap('gh', 'echo', schema := 'gh');
SELECT gh.echo('same-name') AS macro_name;
SELECT message FROM MCP gh.echo(message := 'same-grammar');
SELECT 'dropped:' || rvbbit.mcp_unwrap('gh', schema := 'gh')::VARCHAR AS dropped;
")"
echo "$NAMED" | grep -q "same-name"
echo "$NAMED" | grep -q "same-grammar"
echo "$NAMED" | grep -q "dropped:2"

echo "mcp smoke passed"
