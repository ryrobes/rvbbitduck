#!/usr/bin/env bash
# One process migrates a pre-2a0ed36 ledger. A second process must reopen it.
# The unsigned binary rejects an autoloaded ICU extension, so the migration
# must not leave an AT TIME ZONE statement in the WAL.
set -euo pipefail
DUCKDB="${DUCKDB:-./build/release/duckdb}"
if [ ! -x "$DUCKDB" ]; then
  echo "build the extension first ($DUCKDB is missing)" >&2
  exit 1
fi
DB="$(mktemp /tmp/rvbbit-ledger-reopen-XXXXXX.duckdb)"
rm -f "$DB" "$DB.wal"
"$DUCKDB" -unsigned -no-agent "$DB" -c "
CREATE TABLE ledger(
    seq BIGINT, kind VARCHAR, model VARCHAR, endpoint VARCHAR,
    prompt_tokens BIGINT, completion_tokens BIGINT, cost DOUBLE,
    cache_hit BOOLEAN, latency_ms BIGINT, status INTEGER,
    recorded_at TIMESTAMP);
INSERT INTO ledger VALUES (
    7, 'decision', 'old-model', 'https://example.test',
    3, 4, 0.000000017, false, 5, 200, TIMESTAMP '2024-06-01 12:00:00');
CHECKPOINT;
"
migrate() {
  "$DUCKDB" -unsigned -no-agent -c "
LOAD rvbbit;
SET rvbbit_transport='mock';
SET rvbbit_ignore_env=true;
SET rvbbit_cache_path='$DB';
SELECT model || '|' || typeof(recorded_at) || '|' || cost::VARCHAR
FROM rvbbit.ledger()
WHERE seq = 7;
"
}
ROW1="$(migrate)"
echo "migrate: $ROW1"
echo "$ROW1" | grep -q "old-model|TIMESTAMP WITH TIME ZONE|0.000000017"
ROW2="$(migrate)"
echo "reopen: $ROW2"
echo "$ROW2" | grep -q "old-model|TIMESTAMP WITH TIME ZONE|0.000000017"
rm -f "$DB" "$DB.wal"
echo "ledger reopen finished"
