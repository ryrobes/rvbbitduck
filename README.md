# rvbbitduck

Semantic SQL for DuckDB 2.0 and newer. Decisions, lazy decision trees, and a small set of LLM operators, all as ordinary expressions. One OpenRouter key. No Clover or Hutch gateway.

This is a port of the decision core and the main text operators from [rvbbit](https://github.com/ryrobes/calliope) 1.2.3 (Ryan Robitaille's Postgres extension). The Postgres parser could not host real words like `MEANS` or a `CREATE DECISION TREE` statement. DuckDB 2.0 can, and a vector of up to 2048 rows is already a batch.

The extension you `LOAD` is named `rvbbit`. Functions live in the `rvbbit` schema (`rvbbit.truth`, `rvbbit.decision_tree`) so they do not collide with other extensions. `apart` already owns an unqualified `decision_tree`.

## What works in this version

- `CREATE SECRET (TYPE openrouter, KEY '...')`, plus `OPENROUTER_API_KEY` if no secret is present. Optional `BASE_URL`, `DECISION_MODEL`, `CHAT_MODEL`, `EMBED_MODEL`, and `EMBED_DIM` on the secret. Settings of the same names override those. `rvbbit_embed_dim` of 0 keeps the secret or the default 1024.
- HTTP inside the extension, through libcurl. `LOAD rvbbit` does not need httpfs. Requests share a connection cache and ask for HTTP/2. Each vector dedupes identical bodies and posts them together, bounded by `rvbbit_max_concurrency` (default 8). 429, 408, and 5xx retry with backoff, honoring `Retry-After` up to 5 seconds. A connection failure raises (`rvbbit could not connect to ...`), and so does a non-retryable 4xx (401, 403, 400, and every other 4xx except 408 and 429). Those do not come back as NULL. After the retries are used up, `truth`, `truth_score`, `choose`, and `decide` return NULL, which is not `false` and not a fallback label. `decision_tree` and `run_tree` return a struct with `status = 'unavailable'`. `prompt` and the catalog operators return NULL, except an empty chat completion, which raises. `embed` raises. NULL inputs never call the model. `vcpkg.json` pins `curl[ssl,http2]` at the extension-ci-tools baseline `2026.06.24`. This repository's CI links the system libcurl instead of compiling OpenSSL.
- An in-memory LRU (`rvbbit_cache_size`, default 10000) and, when `rvbbit_cache_path` is set, a DuckDB file with a `judgments` table and a `trees` table.
- Decisions, matched to Calliope's request shape: `POST {base}/api/alpha/decisions` with model `typesafe/jev-1.13` and contract `clover-decisions-v1`. The evidence boundary is prefixed on every non-box question.
- `truth`, `truth_score`, `choose`, `decide`, `truth_question`, `choice_question`.
- `leaf`, `branch`, `choice_branch`, `decision_tree`, `decision_tree_batch`. The tree is validated before any call. Only the path taken is judged. Statuses are `complete`, `unavailable`, `budget_exhausted`, `context_limit`, and `missing_input`.
- `semantic_case` for a first-match list of predicates, evaluated as that same lazy tree.
- Named trees: `save_tree`, `tree`, `run_tree`.
- Fused decisions. Inside one chunk, questions about the same state share a single `POST /api/alpha/decisions` (up to 8). A rejected fused call is sent again as separate requests. Different states stay separate.
- The `rvbbit.operators()` catalog, seeded from Calliope 1.2.3: `means`, `about`, `summarize`, `classify`, `extract`, `condense`, `sentiment`, `contradicts`, `supports`, `implies`, `clean_year` (retry), `redact` (blocking post-ward), `headline` (3 takes and an evaluator), `safe_classify` (LLM step plus `validate_one_of`), and dimension lists `themes`, `tags`, `aspects`, `entities`, `keyphrases`. `prompt` stays free-form.
- `create_operator`, `set_operator_retry`, `set_operator_wards`, and `set_operator_takes`. A custom operator becomes a macro in `main` (`ping(...)`) and is always callable as `rvbbit.exec('ping', ...)`.
- Opt-in grammar: `MEANS`, `ABOUT`, `NEAR`, `ABOVE`, `SUPPORTS`, `CONTRADICTS`, `IMPLIES`, `SEMANTIC CASE`, `CREATE DECISION TREE`, `DECIDE name FOR state`, `FROM MCP`, `CALL MCP`, `ESTIMATE`, and `EXPLAIN RVBBIT`. See [docs/SYNTAX.md](docs/SYNTAX.md).
- Embeddings: `embed` returns `FLOAT[]` at `rvbbit_embed_dim` (default 1024, model `mongodb/voyage-4`; `voyageai/voyage-4` is an alias) via `POST {base}/api/v1/embeddings`. A chunk is deduped and sent in batches of 64. nomic, e5, and bge get Calliope's query/document prefixes before the cache key. `similarity`, `knn_text`, `nearest_label`, `topics`, `dedupe_groups`, and `diff` sit on that cache. `CAST(rvbbit.embed(text) AS FLOAT[1024])` works with DuckDB `NEAREST` and `array_cosine_similarity`.
- `image_part` (data URL or PNG/JPEG bytes), `box_question`, and `locate`. `locate` pins `typesafe/jev-1.14`, skips the evidence boundary, and returns `{top, bottom, left, right, confidence}`. `truth_rank` sends a score question whose `criteria` is an array of levels and returns the legend label for the winning index.
- Catalog operators (`sentiment`, `means`, `about`, and the other single-call operators) batch the chunk in one `FetchPost`, the same way `prompt` does. They follow `SET rvbbit_chat_model` and a secret `CHAT_MODEL`. Chat requests send `reasoning: {enabled: false}` unless `rvbbit_reasoning` says otherwise. An empty completion is an error, not a silent NULL.
- `classify_collection`, `summarize_collection`, `consensus`, and `collection_themes` are real `GROUP BY` aggregates. A group keeps at most 48 distinct texts (each truncated to 400 characters). Groups larger than 12 texts are reduced in chunks of 12, then reduced again. Per-row `themes(text)` still returns that one text's list.
- `rvbbit.ledger()` records each OpenRouter call and each cache hit (model, endpoint, token counts, cost, latency, status, `recorded_at`). `recorded_at` is `TIMESTAMPTZ` in UTC. `ledger().cost` and `rvbbit.spend()` use `DECIMAL(18,9)`, and the spend total is the exact sum of the ledger rows. Cache hits cost 0. The API key is not stored. When `rvbbit_cache_path` is set, the same rows are appended to a `ledger` table in that file. `rvbbit.explain_cost` prices a plan from that ledger without running the statement.

`rvbbit_base_url` defaults to `https://openrouter.ai`. Point it at Hutch or another gateway only if that gateway serves `/api/alpha/decisions`, `/api/v1/chat/completions`, and `/api/v1/embeddings`.

## What is stubbed

- `rowset` and `query` shapes are listed in the catalog and raise when called. Dimension operators return `VARCHAR[]` rather than Postgres `SETOF`.
- SQL validators understand `btrim($output) ~ 'regex'`, `$output !~ 'regex'`, `$output =` / `<>`, `length($inputs->>'field')` comparisons, and `AND` of those. Anything outside that subset is treated as passing, which is how Calliope treats a broken validator. Function-valued validators are stored and not run.
- Heterogeneous `takes.nodes` are stored. Execution covers homogeneous `factor` takes with `vote`, `first_valid`, `evaluator`, and `consensus`.
- The vss HNSW index is not linked. `rvbbit.embed_index(table, text_column)` fills a `FLOAT[N]` column through `embed` (cache and dedupe included). If `vss` is loaded it creates the cosine HNSW index. If not, it says so and `NEAREST` stays a brute-force join. The index scan is `ORDER BY array_cosine_distance(embedding, constant_vector) LIMIT k`. `EXPLAIN` that query and look for `HNSW_INDEX_SCAN`. CI covers the fallback. The HNSW test is skipped when vss is not loaded.
- `knn_text`, `topics`, `dedupe_groups`, and `diff` take `VARCHAR[]`, not a Postgres `regclass` plus a column name. Lists are capped at 2000 texts. `dedupe_groups` is pairwise cosine, so it is O(N²). `topics` runs a small deterministic k-means and caps k at 16. `nearest_label` is the embedding nearest-branch; `semantic_case` stays the Jev tree.
- `image_part` checks the data-URL prefix or the PNG/JPEG signature. Pixel bounds (each side 256–1568) are enforced by Jev, not here. Remote URLs are rejected.
- `truth_rank` follows the live Jev score shape: `criteria` is an array, and the answer is a numeric index plus a `legend`. Calliope 1.2.3 has no score-question SQL. The label returned is `legend[argmax(probabilities)]`, or the rounded index when probabilities are absent.
- A WASM HTTP transport is only a hook. `__EMSCRIPTEN__` builds raise a clear error instead of linking libcurl. Wasm is excluded from the community extension.

## Install and build

Pinned to DuckDB **2.0.1** (`v2.0.1`, `8d78114e90a53823803660bf821f6073ac87da8c`) via the official C++ extension template. `extension-ci-tools` is the `v2.0-cyanoptera` branch, which is the ref `duckdb/community-extensions` uses for 2.0.1. HTTP is this extension's libcurl client: `vcpkg.json` pins `curl[ssl,http2]` at baseline `2026.06.24` (`cd61e1e26a038e82d6550a3ebbe0fbbfe7da78e3`), connections are reused, HTTP/2 is requested when the peer allows it, and httpfs is not required. The Linux test workflow links the system libcurl. The community distribution workflow installs that vcpkg pin.

### Community extension

DuckDB accepted rvbbit. The listing is [rvbbit](https://duckdb.org/community_extensions/extensions/rvbbit). [duckdb/community-extensions#3887](https://github.com/duckdb/community-extensions/pull/3887) was merged on 2026-12-06 at 14:29:47 UTC by sebastiaan-dev. The follow-up [duckdb/community-extensions#3918](https://github.com/duckdb/community-extensions/pull/3918) merged on 2026-12-08 at 14:55:34 UTC and moved the published descriptor to `1b86326e97c112dd43283fe099d6dd50369755f6`. A DuckDB 2.0.1 build installs it with:

```sql
INSTALL rvbbit FROM community;
LOAD rvbbit;
SELECT rvbbit.version();
```

`SET rvbbit_transport = 'mock'` answers without `OPENROUTER_API_KEY`. A live call needs that variable or `CREATE SECRET (TYPE openrouter, KEY '...')`. WASM builds are excluded. That published package includes `rvbbit.explain_cost` and the `ESTIMATE` grammar, and MCP over HTTP and SSE on Windows. On Windows, stdio MCP still raises and says to use http or sse. The submission notes are `community/SUBMITTING.md`.

### Build from source

```sh
git clone --recurse-submodules https://github.com/ryrobes/rvbbitduck.git
cd rvbbitduck
sudo apt-get install -y ninja-build build-essential python3 libcurl4-openssl-dev pkg-config   # once
GEN=ninja make release
```

Binaries:

- `./build/release/duckdb` loads the extension
- `./build/release/test/unittest` runs SQLLogicTests
- `./build/release/extension/rvbbit/rvbbit.duckdb_extension` is the loadable binary

```sh
GEN=ninja make test
```

CI is `.github/workflows/ci.yml` (Linux SQLLogicTests) and `.github/workflows/community_distribution.yml` (the community matrix: `linux_amd64`, `linux_arm64`, `osx_amd64`, `osx_arm64`, `windows_amd64`). Neither calls OpenRouter. `scripts/live_smoke.sh` exits immediately unless `OPENROUTER_API_KEY` is set, and the Linux workflow fails if that variable is present so a secret cannot be spent by accident.

Load a built binary:

```sql
LOAD 'build/release/extension/rvbbit/rvbbit.duckdb_extension';
```

The `./build/release/duckdb` shell links rvbbit, so `LOAD rvbbit` works there. A stock DuckDB binary loads the shared library by path:

```sql
LOAD 'build/release/extension/rvbbit/rvbbit.duckdb_extension';
```

## Quickstart

```sql
LOAD rvbbit;

CREATE SECRET rvbbit (TYPE openrouter, KEY 'sk-or-...');
-- or export OPENROUTER_API_KEY=sk-or-...

SELECT id
FROM tickets
WHERE rvbbit.truth(body, 'The customer explicitly asks to cancel');

SELECT rvbbit.choose(body, ['billing', 'technical problem', 'cancellation', 'other'])
FROM tickets;

SELECT rvbbit.save_tree('churn', rvbbit.branch(
  'Does this customer show meaningful churn risk?',
  yes := rvbbit.branch(
    'Is an unresolved service problem the main concern?',
    yes := rvbbit.leaf('service intervention'),
    no := rvbbit.leaf('relationship review'),
    threshold := 0.7),
  no := rvbbit.leaf('routine follow-up')));

SELECT customer_id, (rvbbit.run_tree('churn', recent_messages)).label
FROM customer_contexts;
```

Sugar, off by default:

```sql
SET active_grammar_extensions = ['rvbbit'];

SELECT * FROM tickets WHERE body MEANS 'customer wants to cancel' ABOVE 0.8;

CREATE DECISION TREE churn AS
  BRANCH 'Does this customer show meaningful churn risk?'
    YES 'retention'
    NO 'routine follow-up';

SELECT (DECIDE churn FOR recent_messages).label FROM customer_contexts;

-- Custom operator. ping() is a macro in main; rvbbit.exec is the qualified form.
SELECT rvbbit.create_operator(
  'ping', ['text'], 'text',
  'Reply briefly.',
  'TEXT: {{ text }}\n\nReply:');

SELECT rvbbit.nearest_label(
  body, ['cancel the subscription', 'thanks for the help'], ['billing', 'praise'], 'other')
FROM tickets;

SELECT d.text
FROM (SELECT rvbbit.embed('cancel my subscription')::FLOAT[1024] AS embedding) q
JOIN docs d
NEAREST 1 BY SIMILARITY array_cosine_similarity(q.embedding, d.embedding);

SELECT (rvbbit.locate('[' || rvbbit.image_part(photo) || ']', 'the visible damage')).top
FROM listings;
```

Tests set `rvbbit_transport` to `mock`. That transport never leaves the process. `rvbbit_ignore_env` stops a developer key from satisfying a missing-secret test.

## How this differs from the other Jev extensions

| Extension | What it is | What it does not do |
|---|---|---|
| `decide` | `decision`, `decision_prob`, `decision_choice`, `decision_score` over OpenAI Decisions / Jev. Small batches, low concurrency. | No trees, no grammar, no shared chat operators. |
| `jev` | `jev`, `jev_prob`, `jev_choice`, `jev_score`, `jev_eval`. | Scalar judgments only. |
| `querio_jev` | OpenRouter, a disk cache, dedupe, httpfs. | No lazy tree, no path trace. |
| `typed_ai` | `typed_is`, `typed_pick`, `typed_score`, `typed_box`, budgets. | No tree walk. |
| `anofox_decide` | Many backends, including ONNX, plus calibration metrics. | No OpenRouter tree language. |
| `dc` | A fast path and a slow path. | No grammar and no decision tree. |
| `ai` | A wide LLM suite, including `ai_jev` / `ai_decide`, many providers. | Not a port of rvbbit's tree contract. |
| `flock` | `llm_complete`, filter, reduce, embeddings, and MODEL/PROMPT objects. | Objects are prompts, not a lazy judged tree. |
| `apart` | A numeric affine `decision_tree`. | Name collision only. Different function, different schema. |

What you get here that those do not: a lazy tree with prior-judgment context, evidence binding, an audited path, and wave batching across the rows of a vector; SQL that composes in `WHERE` / `JOIN` / `GROUP BY`; and opt-in words (`MEANS`, `SEMANTIC CASE`, `CREATE DECISION TREE`) that desugar to those functions.

## Grammar experiment

The 2.0.1 `GrammarExtension` API is enough to add rules, prepend expression alternatives, and add a statement, as long as the transform returns a normal DuckDB AST node. That is how the sugar is implemented: no new physical operator.

It is not enough, without replacing a core expression rule, to drop a new infix into the comparison precedence cleanly. `MEANS`, `ABOUT`, and `NEAR` are a dedicated expression alternative, not a change to `LIKE` or `ComparisonOperator`. Details, including the forms that did not fit, are in [docs/SYNTAX.md](docs/SYNTAX.md).

## Function reference

[docs/FUNCTIONS.md](docs/FUNCTIONS.md) is the catalog. For each function it has the arguments and defaults, the return type, a one-line description, and a small example. Grammar forms there link to [docs/SYNTAX.md](docs/SYNTAX.md) instead of repeating the grammar. `scripts/check_functions.py` fails CI if that page and `duckdb_functions()` disagree about the `rvbbit` schema.

| Category | Functions |
|---|---|
| Decisions | `truth`, `truth_score`, `choose`, `decide`, `truth_question`, `choice_question`, `semantic_case`, `prompt` |
| Trees | `leaf`, `branch`, `choice_branch`, `decision_tree`, `decision_tree_batch`, `save_tree`, `tree`, `run_tree` |
| Catalog operators | `means`, `about`, `summarize`, `classify`, `extract`, `condense`, `sentiment`, `contradicts`, `supports`, `implies`, `clean_year`, `redact`, `headline`, `safe_classify`, `themes`, `tags`, `aspects`, `entities`, `keyphrases`, `exec` |
| Aggregates | `classify_collection`, `summarize_collection`, `consensus`, `collection_themes` |
| Embeddings | `embed`, `similarity`, `nearest_label`, `embed_index`, `knn_text`, `topics`, `dedupe_groups`, `diff` |
| Vision and rank | `image_part`, `box_question`, `locate`, `truth_rank` |
| Ledger | `ledger`, `spend`, `ledger_reset` |
| Cost | `explain_cost` |
| Operator DDL | `create_operator`, `set_operator_retry`, `set_operator_wards`, `set_operator_takes`, `operators` |
| Session | `version`, `key_source`, `secret_configured`, `grammar_registered`, `cache_purge`, `cache_clear_memory`, `cache_stats`, `http_log`, `http_log_reset`, `max_post_batch`, `mock_reset`, `mock_fail_next`, `mock_noul` |
| MCP | `mcp_attach`, `mcp_detach`, `mcp_probe`, `mcp_servers`, `mcp_tools`, `mcp_resources`, `mcp_calls`, `mcp_call`, `mcp_text`, `mcp_rows`, `mcp_wrap`, `mcp_unwrap`, `mcp_args`, `mcp_is_error`, `mcp_loopback` |

`MEANS`, `ABOUT`, `NEAR`, `ABOVE`, `SUPPORTS`, `CONTRADICTS`, `IMPLIES`, `SEMANTIC CASE`, `DECIDE`, `CREATE DECISION TREE`, `FROM MCP`, `CALL MCP`, `ESTIMATE`, and `EXPLAIN RVBBIT` are the grammar forms. Turn them on with `SET active_grammar_extensions = ['rvbbit']`.

## Estimating cost

`rvbbit.explain_cost(sql)` plans one statement and does not run it. Each rvbbit call becomes a row: function, model, where the arguments came from, DuckDB's row estimate, cache hit rate, estimated calls, prompt and completion tokens, USD cost, latency, a confidence, and notes. The last row is `TOTAL`.

`ESTIMATE <query>` and `EXPLAIN RVBBIT <query>` are that function when `SET active_grammar_extensions = ['rvbbit']`. Plain `EXPLAIN` is still DuckDB's explain.

The estimate uses two pieces of history, and nothing else:

- **Ledger.** For a model the ledger has already priced, the hit rate is cache hits over ledger rows, and token, cost, and latency averages come from the non-hit rows. A model with no priced call leaves `est_cost_usd` and `est_latency_ms` NULL. The estimate does not invent a price.
- **Constant-argument cache probe.** When every argument is a constant, the planner looks up the same cache key runtime would use. A hit is 0 calls and a hit rate of 1. A miss is the row count and a hit rate of 0, even if the ledger is empty.

```sql
SET rvbbit_transport = 'mock';
SET rvbbit_ignore_env = true;

SELECT function, model, arg_source, cast(est_calls AS INTEGER) AS calls,
       est_cost_usd IS NULL AS unpriced, confidence
FROM rvbbit.explain_cost($$
  SELECT rvbbit.truth('please cancel', 'wants to cancel')
$$)
WHERE function = 'truth';
-- truth | typesafe/jev-1.13 | constant | 1 | true | medium
```

That constant is not in the cache and the ledger has no price, so the call count is 1 and the cost is NULL. Prompt tokens fall back to `characters / 4` (7 for that pair of strings).

The limits, on purpose:

- Column text length is unknown. The estimate does not sample the table. `characters / 4` applies only to constant text, and only when the ledger has no token average.
- `est_rows` is DuckDB's cardinality after optimization. A bad cardinality is a bad call count. A `LIMIT` above a volatile projection is applied here, because DuckDB often will not push that limit through the function.
- A model that comes from a column is priced as the session default (`rvbbit_decision_model`, `rvbbit_chat_model`, `rvbbit_embed_model`, `rvbbit_vision_model`). The estimate cannot see which model a later row will pick.
- Retries are not included. `clean_year`, a blocking ward, and a 429 are counted as the first attempt.
- A decision tree is expanded. A cached judgment follows that branch. With no cached judgment the branch probability is 0.5.
- Aggregates (`classify_collection` and the others) are counted by group and by batch of 12, not by input row. Distinct texts are assumed equal to the row count and capped at 48.
- MCP is an invocation count. It is not priced: token, cost, and latency stay empty. `mcp_rows` is not called while estimating.

## Settings

| Setting | Default | Role |
|---|---|---|
| `rvbbit_transport` | `live` | `mock` answers locally. Tests use this. |
| `rvbbit_max_concurrency` | `8` | In-flight HTTP cap for OpenRouter, and the fallback when a provider secret omits `MAX_CONCURRENCY`. Each provider has its own cap. |
| `rvbbit_max_retries` | `3` | Extra attempts after 429 or 5xx. |
| `rvbbit_retry_base_ms` | `200` | First backoff. Later attempts double it, capped at 2s. |
| `rvbbit_cache_size` | `10000` | LRU entries. |
| `rvbbit_cache_path` | empty | DuckDB file for `judgments` and `trees`. |
| `rvbbit_base_url` | empty | Overrides the OpenRouter origin. Named providers and raw addresses keep their own origin. |
| `rvbbit_decision_model` | empty | Jev model. A bare id stays on OpenRouter. `name:model` uses a provider secret. `http://host:port/model` is a raw address. |
| `rvbbit_chat_model` | empty | Chat model. Same three forms as `rvbbit_decision_model`. |
| `rvbbit_embed_model` | empty | Embeddings model. Same three forms. Empty uses the secret or `mongodb/voyage-4`. `voyageai/voyage-4` is rewritten only on OpenRouter. |
| `rvbbit_vision_model` | empty | `locate`'s model. Empty keeps `typesafe/jev-1.14` on OpenRouter. Same three forms. |
| `rvbbit_embed_dim` | `0` | `0` uses the secret or 1024. Any other value is the list length `embed` returns and the `dimensions` field sent to OpenRouter. |
| `rvbbit_reasoning` | `disabled` | `disabled` sends `{"enabled": false}`. `none`, `minimal`, `low`, `medium`, and `high` send `{"effort": ...}`. `enabled` turns reasoning on. |
| `rvbbit_timeout_sec` | `60` | Timeout for one POST. Connect timeout is 10 seconds. |
| `rvbbit_tls_verify` | `true` | Set false only for a local certificate, as `scripts/transport_smoke.sh` does. |
| `rvbbit_ignore_env` | `false` | Ignore `OPENROUTER_API_KEY`. |
| `rvbbit_mcp_allowed_commands` | empty | Exact absolute paths allowed to spawn for stdio MCP. Empty denies all stdio. `lock_configuration` freezes it. |
| `rvbbit_mcp_policy` | empty | JSON, or a path to JSON, allowing or denying server tools for read and mutate. Empty allows every attached tool. `lock_configuration` freezes it. |
| `rvbbit_mcp_max_mutations` | `100` | MCP mutations allowed in one query. `lock_configuration` freezes it. |
| `rvbbit_mcp_allow_in_txn` | `false` | Permit a mutation inside `BEGIN`. `lock_configuration` freezes it. |
| `rvbbit_mcp_server_concurrency` | `4` | In-flight HTTP calls per MCP server. stdio stays at one. `lock_configuration` freezes it. |
| `rvbbit_mcp_read_tools` | empty | JSON object of server name to tool globs, such as `{"gh":["read_*","list_*"]}`. A match forces a read. `lock_configuration` freezes it. |

`rvbbit.cache_stats()`, `rvbbit.cache_purge()`, `rvbbit.cache_clear_memory()`, and `rvbbit.http_log()` inspect the engine. `mock_reset`, `mock_fail_next`, and `mock_noul` exist so tests can force a score or a 429 without a socket.

## Local and alternate providers

OpenRouter remains the default. Every POST goes through one resolver. A bare id such as `typesafe/jev-1.13` stays on OpenRouter. A slash before any colon is an OpenRouter id, so `typesafe/jev:1.13` is not a provider. `name:model` is a provider, and the name cannot contain `/`.

A raw address is `http://` or `https://`, an optional `userinfo@` key, `host[:port]`, and a `/model-id` path. `http://192.168.1.50:8000/jev-local` posts decisions to `http://192.168.1.50:8000/api/alpha/decisions` with model `jev-local`. Chat and embeddings on a raw host use `/v1/chat/completions` and `/v1/embeddings`. The key, if present, is never logged.

```sql
CREATE SECRET gpu (
    TYPE rvbbit_provider,
    BASE_URL 'http://3090:8000',
    API 'openai',
    KEY 'optional',
    MAX_CONCURRENCY 2
);
SET rvbbit_chat_model = 'gpu:llama';
SET rvbbit_embed_model = 'gpu:bge-m3';
SELECT rvbbit.embed('cancel the order');
```

That is the shape for a vLLM or llama.cpp server. `API 'openai'` has no decisions endpoint unless you add `DECISIONS true`, which also posts `POST {origin}/api/alpha/decisions`. Without it, a decision or `locate` call names the provider and says a chat structured-output fallback is not implemented yet. `API 'openrouter'` uses the OpenRouter paths on that origin. `ledger()` adds `provider` and `base_host`. Calls elsewhere cost 0 unless the response reports `usage.cost`. The cache key includes the provider and the base URL.

`model :=` is accepted on `truth`, `truth_score`, `choose`, `decide`, `semantic_case`, `prompt`, the tree runners, `embed`, `locate`, and `truth_rank`. Catalog operators, aggregates, and the embedding table functions follow the session setting. A per-call argument on those is planned. The parse rules and secret options are in [docs/FUNCTIONS.md](docs/FUNCTIONS.md).

## MCP

`rvbbit.mcp_attach`, `mcp_call`, `mcp_text`, and `mcp_rows` talk to a Model Context Protocol server from SQL. HTTP (streamable, plus legacy SSE) runs on Linux, macOS, and Windows. stdio runs on Linux and macOS. On Windows, stdio raises `stdio local servers aren't supported on Windows yet; use http or sse`. The secret type is `rvbbit_mcp`, not duckdb_mcp's attach form.

```sql
CREATE SECRET gh (TYPE rvbbit_mcp, TRANSPORT 'http', URL 'https://mcp.example/mcp', TOKEN '...');
SELECT rvbbit.mcp_attach('gh', 'gh');
SELECT rvbbit.mcp_text('gh', 'search', '{"q":"cancel"}');
```

Stdio commands must be absolute paths listed in `rvbbit_mcp_allowed_commands`. A tool is a read when `rvbbit_mcp_read_tools` matches it, else when the secret's `MUTATE_TOOLS` does not and `READ_TOOLS` does, else when the server sent `readOnlyHint`. Those secret lists are a comma string, a JSON array, or a SQL list, and a mutate glob wins when both match. No hint means a mutation. `mcp_tools()` shows that choice in `mode` and `source` (`setting`, `secret`, `hint`, or `default`). Reads can be cached. Mutations are not, and they are refused inside an explicit transaction unless `rvbbit_mcp_allow_in_txn` is set.

`mcp_rows` calls the tool once at bind and freezes the columns from that response. An array, or an object that holds one array, becomes columns. An object with no array, such as filesystem `list_directory`'s `{"content":"..."}`, is one row. Otherwise each content block is a row, unless a text block is a JSON array of objects. Details are in [docs/FUNCTIONS.md](docs/FUNCTIONS.md).

`mcp_wrap` creates a scalar macro and a table macro per tool. The schema defaults to `mcp_<server>`. `schema := 'gh'` uses the attach name instead. A read scalar returns text. A mutation scalar returns `STRUCT(result, is_error)`, and its table macro returns those columns, matching `CALL MCP`. An object argument, or an array of objects, is `JSON`. `mcp_unwrap` as a table lists the dropped macros. As a scalar it returns how many it dropped. The mode and the policy still apply when the macro runs.

```sql
SELECT * FROM rvbbit.mcp_wrap('gh');
SELECT * FROM mcp_gh.list_directory('.');
SELECT * FROM mcp_gh.create_issue('cancel');
SET active_grammar_extensions = ['rvbbit'];
SELECT * FROM MCP gh.list_directory(path := '.');
SELECT * FROM MCP mcp_gh.list_directory(path := '.');
CALL MCP gh.create_issue(title := 'cancel') WITH IDEMPOTENCY 'idem-1';
```

`FROM MCP` is `mcp_rows`. `CALL MCP` is one `mcp_call` and returns `result` plus `is_error`. Arguments are constants: a join on the result works, and a lateral reference to another row's column does not, because the tool call is fixed at bind. Details are in [docs/FUNCTIONS.md](docs/FUNCTIONS.md).

Leave `rvbbit_mcp_policy` empty only for a trusted local session. A front door should deny by default and then `SET lock_configuration = true`.

## Next

1. **Heterogeneous `takes.nodes`.** Homogeneous `factor` takes already run. The receipt ledger is already `rvbbit.ledger()` / `rvbbit.spend()`.
2. **HNSW persistence and tuning.** `embed_index` creates the cosine index when `vss` is loaded. Index options such as `M` and `ef_construction` are still the `CREATE INDEX ... WITH (...)` form.
3. **Grammar precedence, only if the API grows.** `FROM MCP` and `CALL MCP` are in. A real precedence slot for word operators, and a `WHEN` arm that can hold a comparison, still are not: the grammar API cannot insert a level into `ComparisonExpression` without replacing that rule. Until then the function form stays the contract for those.
4. **Live checks, still outside CI.** `scripts/live_smoke.sh` runs truth, choose, embed, locate, truth_rank, a nested `no` branch, `classify_collection`, and the ledger when `OPENROUTER_API_KEY` is set. CI runs `scripts/transport_smoke.sh` against a local HTTP/HTTPS server instead, and refuses to spend a key.
5. **WASM transport.** The native client is libcurl. An emscripten build needs its own POST implementation behind `LivePostMany`.

## License

MIT. Copyright 2026 Ryan Robitaille.
