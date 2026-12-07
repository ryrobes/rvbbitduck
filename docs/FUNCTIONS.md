# Function reference

Every function registered in the `rvbbit` schema is listed here. `scripts/check_functions.py` fails if this page drifts from `duckdb_functions()`. Grammar forms are named at the bottom and specified in [SYNTAX.md](SYNTAX.md).

Examples use `SET rvbbit_transport = 'mock'`, so the outputs below are the mock embedder and the mock judge. A live key returns the model's own text.

## Contents

- [Decisions](#decisions)
- [Trees](#trees)
- [Catalog operators](#catalog-operators)
- [Aggregates](#aggregates)
- [Embeddings and NEAREST](#embeddings-and-nearest)
- [Vision, locate, and rank](#vision-locate-and-rank)
- [Ledger](#ledger)
- [Cost estimate](#cost-estimate)
- [Operator DDL](#operator-ddl)
- [Session and test helpers](#session-and-test-helpers)
- [Grammar](#grammar)
- [Settings and the secret](#settings-and-the-secret)

## Decisions

A connection failure raises (`rvbbit could not connect to ...`). A non-retryable 4xx raises too: 401, 403, 400, and every other 4xx except 408 and 429. Those do not come back as NULL. 429, 408, and 5xx are retried. After those retries are used up, `truth`, `truth_score`, `choose`, and `decide` return NULL. That NULL is not `false` and not a fallback label. `decision_tree` and `run_tree` return the tree struct with `status = 'unavailable'`. `semantic_case`, `prompt`, and the catalog operators return NULL, except an empty chat completion, which raises. `embed` raises. NULL inputs skip the call.

### `rvbbit.truth(state VARCHAR, predicate VARCHAR, threshold DOUBLE = 0.5, model VARCHAR = NULL) → BOOLEAN`

True when the state meets the predicate at or above the threshold.

```sql
SELECT rvbbit.truth('please cancel the appointment', 'the customer wants to cancel');
-- true
```

### `rvbbit.truth_score(state VARCHAR, predicate VARCHAR, model VARCHAR = NULL) → DOUBLE`

The same judgment as a score in `[0, 1]`.

```sql
SELECT rvbbit.truth_score('please cancel the appointment', 'the customer wants to cancel');
-- 0.91
```

### `rvbbit.choose(state VARCHAR, categories VARCHAR or VARCHAR[], model VARCHAR = NULL) → VARCHAR`

One label from the allowed list.

```sql
SELECT rvbbit.choose('this is a billing problem', ['billing', 'technical', 'other']);
-- billing
```

### `rvbbit.decide(state VARCHAR, questions VARCHAR, model VARCHAR = NULL) → VARCHAR`

Runs a JSON object of typed questions. `model` NULL uses the configured decision model.

```sql
SELECT rvbbit.decide('please cancel', '{"cancel":{"type":"noul","instructions":"wants to cancel"}}');
```

### `rvbbit.truth_question(predicate VARCHAR) → VARCHAR`

Builds the JSON question `truth` sends.

### `rvbbit.choice_question(categories VARCHAR or VARCHAR[]) → VARCHAR`

Builds the JSON question `choose` sends.

### `rvbbit.semantic_case(state VARCHAR, predicates VARCHAR[], labels VARCHAR[], otherwise_label VARCHAR = 'unmatched', model VARCHAR = NULL) → VARCHAR`

### `rvbbit.semantic_case(state VARCHAR, predicates VARCHAR[], labels VARCHAR[], thresholds DOUBLE[], otherwise_label VARCHAR = 'unmatched', model VARCHAR = NULL) → VARCHAR`

First matching predicate wins. The five-argument form uses a threshold per predicate.

```sql
SELECT rvbbit.semantic_case(
    'please cancel this subscription',
    ['Does the customer want to cancel?', 'Is billing the concern?'],
    ['retention', 'finance'],
    'routine');
-- retention
```

### `rvbbit.prompt(text VARCHAR, instruction VARCHAR, model VARCHAR = NULL) → VARCHAR`

One chat completion. The instruction is the task. The text is the evidence.

```sql
SELECT rvbbit.prompt('please cancel the order', 'Reply in one word.');
```

## Trees

`decision_tree`, `decision_tree_batch`, and `run_tree` return this struct, or a list of it:

`STRUCT(version VARCHAR, tree_id VARCHAR, status VARCHAR, label VARCHAR, steps INTEGER, path VARCHAR, error VARCHAR, stopped_at VARCHAR, missing_inputs VARCHAR)`

### `rvbbit.leaf(label VARCHAR) → VARCHAR`

A terminal node. The value is JSON the walker understands.

### `rvbbit.branch(question VARCHAR, yes VARCHAR, no VARCHAR, threshold DOUBLE = 0.5, inputs VARCHAR[] = NULL) → VARCHAR`

A yes/no node. `yes` and `no` are node JSON from `leaf`, `branch`, or `choice_branch`.

### `rvbbit.choice_branch(question VARCHAR, choices VARCHAR, routes VARCHAR, inputs VARCHAR[] = NULL) → VARCHAR`

A multi-way node. `choices` and `routes` are JSON arrays of the same length.

### `rvbbit.decision_tree(state VARCHAR, tree VARCHAR, max_steps INTEGER = 16, model VARCHAR = NULL) → tree struct`

Walks a tree. The nested `no` branch on a thank-you note returns `routine`.

```sql
SELECT (rvbbit.decision_tree(
    'thanks for the help today',
    rvbbit.branch('the customer wants to cancel',
        yes := rvbbit.leaf('retention'),
        no := rvbbit.branch('this is about billing',
            yes := rvbbit.leaf('finance'),
            no := rvbbit.leaf('routine'))))).label;
-- routine
```

### `rvbbit.decision_tree_batch(states VARCHAR[], tree VARCHAR, max_steps INTEGER = 16, model VARCHAR = NULL) → tree struct[]`

The same walk for many states. One shared question is one HTTP call.

### `rvbbit.save_tree(name VARCHAR, tree VARCHAR) → BOOLEAN`

Stores a named tree in memory and, when `rvbbit_cache_path` is set, in that file.

### `rvbbit.tree(name VARCHAR) → VARCHAR`

Returns the stored tree JSON.

### `rvbbit.run_tree(name VARCHAR, state VARCHAR, max_steps INTEGER = 16, model VARCHAR = NULL) → tree struct`

Walks a tree saved with `save_tree`.

## Catalog operators

These are the seeded operators. `rvbbit.operators()` lists `name`, `shape`, `return_type`, `arg_names`, `model`, `parser`, `infix_word`, `description`, and whether retry, wards, takes, or steps are set. `rvbbit.exec(name, a [, b [, c]]) → VARCHAR` runs one by name.

Mock outputs below are the deterministic stand-ins.

| Function | Returns | What it does |
|---|---|---|
| `rvbbit.means(text VARCHAR, criterion VARCHAR)` | `BOOLEAN` | Does the text express the criterion? |
| `rvbbit.about(text VARCHAR, topic VARCHAR)` | `DOUBLE` | Relevance in `[0, 1]`. |
| `rvbbit.summarize(text VARCHAR)` | `VARCHAR` | One sentence. |
| `rvbbit.classify(text VARCHAR, categories VARCHAR)` | `VARCHAR` | One category from the comma-separated list. |
| `rvbbit.extract(text VARCHAR, what VARCHAR)` | `VARCHAR` | The value described by `what`, or `NULL`. |
| `rvbbit.condense(text VARCHAR)` | `VARCHAR` | A 1–3 sentence summary. |
| `rvbbit.sentiment(text VARCHAR)` | `VARCHAR` | `positive`, `negative`, `neutral`, or `mixed`. |
| `rvbbit.contradicts(a VARCHAR, b VARCHAR)` | `BOOLEAN` | A and B cannot both be true. |
| `rvbbit.supports(a VARCHAR, b VARCHAR)` | `BOOLEAN` | A is evidence for B. |
| `rvbbit.implies(a VARCHAR, b VARCHAR)` | `BOOLEAN` | A entails B. |
| `rvbbit.clean_year(text VARCHAR)` | `VARCHAR` | A 4-digit year, or `unknown`. Retries until the shape matches. |
| `rvbbit.redact(text VARCHAR)` | `VARCHAR` | Strips emails, phones, and similar identifiers. |
| `rvbbit.headline(text VARCHAR)` | `VARCHAR` | A short headline. Three takes, then an evaluator. |
| `rvbbit.safe_classify(text VARCHAR, categories VARCHAR)` | `VARCHAR` | Classifies, then clamps the answer to the list. |
| `rvbbit.themes(text VARCHAR)` | `VARCHAR[]` | Up to five theme labels for one text. |
| `rvbbit.tags(text VARCHAR)` | `VARCHAR[]` | Filing tags for one text. |
| `rvbbit.aspects(text VARCHAR)` | `VARCHAR[]` | Product aspects mentioned in one review. |
| `rvbbit.entities(text VARCHAR)` | `VARCHAR[]` | Named entities in one text. |
| `rvbbit.keyphrases(text VARCHAR)` | `VARCHAR[]` | Salient noun phrases in one text. |

```sql
SELECT rvbbit.sentiment('please cancel this order');
-- negative

SELECT rvbbit.means('please cancel this order', 'wants to cancel');
-- true

SELECT rvbbit.themes('please cancel the billing problem');
-- [Cancellation, Billing]
```

## Aggregates

A group keeps at most 48 distinct texts, each cut at 400 characters. More than 12 texts are reduced in chunks. Several of these in one `GROUP BY` share one chat POST.

### `rvbbit.classify_collection(text VARCHAR, categories VARCHAR) → VARCHAR`

One category for the group. `categories` should be constant inside the group.

```sql
SELECT region, rvbbit.classify_collection(body, 'billing,shipping,other')
FROM tickets
GROUP BY region;
-- east | billing
-- west | shipping
```

### `rvbbit.summarize_collection(text VARCHAR) → VARCHAR`

One sentence for the group.

```sql
SELECT rvbbit.summarize_collection(body) FROM (VALUES ('revenue grew in asia')) t(body);
-- Summary of: - revenue grew in asia
```

### `rvbbit.consensus(text VARCHAR) → VARCHAR`

One consensus sentence for the group.

```sql
SELECT rvbbit.consensus(body) FROM (VALUES ('please cancel the billing charge')) t(body);
-- consensus: - please cancel the billing charge
```

### `rvbbit.collection_themes(text VARCHAR) → VARCHAR[]`

Themes for the group, not the per-row `themes` list.

```sql
SELECT rvbbit.collection_themes(body)
FROM (VALUES ('please cancel the billing problem')) t(body);
-- [Cancellation, Billing]
```

## Embeddings and NEAREST

### `rvbbit.embed(text VARCHAR, mode VARCHAR = '', model VARCHAR = NULL) → FLOAT[]`

The list length is `rvbbit_embed_dim` when that is at least 2, otherwise the secret or 1024. `mode` is `query` or `document` for nomic, e5, and bge prefixes. Empty sends the raw text.

```sql
SELECT len(rvbbit.embed('please cancel the order'));
-- 1024
```

### `rvbbit.similarity(left VARCHAR, right VARCHAR) → DOUBLE`

Cosine of the two embeddings.

### `rvbbit.nearest_label(text VARCHAR, conditions VARCHAR[], results VARCHAR[], otherwise_label VARCHAR = '', min_score DOUBLE = 0) → VARCHAR`

The result whose condition vector is nearest, or `otherwise_label` below `min_score`.

### `rvbbit.embed_index(table_name VARCHAR, text_column VARCHAR, embedding_column VARCHAR = 'embedding', mode VARCHAR = '') → VARCHAR`

Adds or fills `embedding_column` as `FLOAT[N]` by calling `embed`, so the cache and dedupe apply. When `vss` is loaded, creates a cosine HNSW index. When it is not, the message says search stays brute force.

```sql
SELECT rvbbit.embed_index('tickets', 'body');
-- Filled "main"."tickets".embedding as FLOAT[1024] (3 rows embedded). vss is not loaded, so search stays brute force. ...
```

The index scan is a top-k over cosine distance, with a constant query vector. `rvbbit.embed` is volatile, so embed the query first and pass the list. `HNSW_INDEX_SCAN` in the physical plan means the index was used.

```sql
EXPLAIN
SELECT body FROM tickets
ORDER BY array_cosine_distance(embedding, [/* 1024 floats */]::FLOAT[1024])
LIMIT 5;
```

`NEAREST BY SIMILARITY` stays a lateral join and does not use the index. It is the brute-force shape, including when vss is not loaded. See [SYNTAX.md](SYNTAX.md).

```sql
SELECT d.body
FROM (SELECT rvbbit.embed('cancel my subscription')::FLOAT[1024] AS embedding) q
JOIN tickets d
NEAREST 1 BY SIMILARITY array_cosine_similarity(q.embedding, d.embedding);
-- please cancel the order
```

### `rvbbit.knn_text(query VARCHAR, texts VARCHAR[], k INTEGER) → TABLE(value VARCHAR, score DOUBLE)`

### `rvbbit.topics(texts VARCHAR[], k INTEGER) → TABLE(cluster_id INTEGER, size INTEGER, exemplar VARCHAR)`

### `rvbbit.dedupe_groups(texts VARCHAR[]) → TABLE(group_id INTEGER, representative VARCHAR, size INTEGER, members VARCHAR[])`

### `rvbbit.dedupe_groups(texts VARCHAR[], threshold DOUBLE) → TABLE(group_id INTEGER, representative VARCHAR, size INTEGER, members VARCHAR[])`

The one-argument form uses cosine threshold 0.7. Texts at or above the threshold share a group.

### `rvbbit.diff(left VARCHAR[], right VARCHAR[], k INTEGER) → TABLE(text VARCHAR, novelty DOUBLE)`

## Vision, locate, and rank

### `rvbbit.image_part(image VARCHAR or BLOB) → VARCHAR`

Wraps a data URL or PNG/JPEG bytes as a model image part. No network call.

### `rvbbit.box_question(target VARCHAR) → VARCHAR`

The JSON box question `locate` sends.

### `rvbbit.locate(state VARCHAR, target VARCHAR, model VARCHAR = NULL) → STRUCT(top DOUBLE, bottom DOUBLE, left DOUBLE, right DOUBLE, confidence DOUBLE)`

A box, as fractions of the image, from Jev 1.14. `model` NULL uses the configured decision model.

```sql
SELECT (rvbbit.locate(rvbbit.image_part(photo), 'the cancel button')).top;
```

### `rvbbit.truth_rank(state VARCHAR, question VARCHAR, levels VARCHAR[], model VARCHAR = NULL) → VARCHAR`

One of `levels`. The mock maps a slow meal to a label in that list.

```sql
SELECT rvbbit.truth_rank(
    'this is a billing problem',
    'which queue should take it',
    ['billing', 'shipping', 'other']);
-- billing
```

## Ledger

### `rvbbit.ledger() → TABLE(seq BIGINT, kind VARCHAR, model VARCHAR, endpoint VARCHAR, prompt_tokens BIGINT, completion_tokens BIGINT, cost DECIMAL(18,9), cache_hit BOOLEAN, latency_ms BIGINT, status INTEGER, recorded_at TIMESTAMPTZ, provider VARCHAR, base_host VARCHAR)`

One row per call and per cache hit. `provider` is `openrouter`, a `rvbbit_provider` name, or `raw`. `base_host` is the host and port only. `recorded_at` is UTC and renders in the session time zone. Cache hits cost 0. A non-OpenRouter call costs 0 unless the response reports `usage.cost`. The API key is never stored.

### `rvbbit.spend() → TABLE(requests BIGINT, http_requests BIGINT, cache_hits BIGINT, prompt_tokens BIGINT, completion_tokens BIGINT, cost DECIMAL(18,9))`

`cost` is the exact sum of `ledger().cost`.

```sql
SELECT rvbbit.ledger_reset();
SELECT rvbbit.truth('please cancel the appointment', 'the customer wants to cancel');
SELECT rvbbit.truth('please cancel the appointment', 'the customer wants to cancel');
SELECT http_requests, cache_hits, cost FROM rvbbit.spend();
-- 1 | 1 | 0.000000017
```

The mock decision costs `0.000000017`. The second call is a cache hit and costs `0.000000000`. `spend().cost` equals `sum(ledger().cost)`.

### `rvbbit.ledger_reset() → BOOLEAN`

Clears the in-memory ledger and, when a cache file is open, deletes its `ledger` rows.

## Operator DDL

### `rvbbit.create_operator(name VARCHAR, arg_names VARCHAR[], return_type VARCHAR, system_prompt VARCHAR = '', user_prompt VARCHAR = '', shape VARCHAR = 'scalar', model VARCHAR = 'openai/gpt-6-luna', parser VARCHAR = NULL, max_tokens INTEGER = 256, description VARCHAR = '', steps VARCHAR = NULL, infix_word VARCHAR = '') → VARCHAR`

Creates a catalog operator. A scalar or dimension operator with 1 to 3 arguments also becomes a macro in `main`, and the result is `macro`. Otherwise the result is `exec` and the operator is only `rvbbit.exec`. An omitted parser is `yes_no` for `bool`, `score_0_1` for `float8`, and `strip` otherwise.

### `rvbbit.set_operator_retry(name VARCHAR, retry_config VARCHAR = NULL) → BOOLEAN`

### `rvbbit.set_operator_wards(name VARCHAR, wards_config VARCHAR = NULL) → BOOLEAN`

### `rvbbit.set_operator_takes(name VARCHAR, takes_config VARCHAR = NULL) → BOOLEAN`

### `rvbbit.operators() → TABLE(name VARCHAR, shape VARCHAR, return_type VARCHAR, arg_names VARCHAR, model VARCHAR, parser VARCHAR, infix_word VARCHAR, description VARCHAR, has_retry BOOLEAN, has_wards BOOLEAN, has_takes BOOLEAN, has_steps BOOLEAN)`

### `rvbbit.exec(name VARCHAR, a VARCHAR [, b VARCHAR [, c VARCHAR]]) → VARCHAR`

## Session and test helpers

| Function | Returns | What it does |
|---|---|---|
| `rvbbit.version()` | `VARCHAR` | Extension build id. |
| `rvbbit.key_source()` | `VARCHAR` | `secret`, `env`, or `none`. |
| `rvbbit.secret_configured()` | `BOOLEAN` | A key is available. |
| `rvbbit.grammar_registered()` | `BOOLEAN` | The grammar extension object was registered. |
| `rvbbit.cache_purge()` | `BOOLEAN` | Drops memory and file cache entries. |
| `rvbbit.cache_clear_memory()` | `BOOLEAN` | Drops only the memory cache. |
| `rvbbit.cache_stats()` | `TABLE(hits, misses, l2_hits, entries, http_calls BIGINT)` | Cache counters. |
| `rvbbit.http_log()` | `TABLE(seq BIGINT, kind VARCHAR, url VARCHAR, status INTEGER, body VARCHAR)` | Recent HTTP calls. The key is not logged. |
| `rvbbit.http_log_reset()` | `BOOLEAN` | Clears that log and the batch counter. |
| `rvbbit.max_post_batch()` | `BIGINT` | Largest POST since the last reset, in distinct bodies. |
| `rvbbit.mock_reset()` | `BOOLEAN` | Clears mock failures and noul overrides. |
| `rvbbit.mock_fail_next(count INTEGER, status INTEGER)` | `BOOLEAN` | The next `count` mock calls return `status`. |
| `rvbbit.mock_fail_next(count INTEGER, status INTEGER, body VARCHAR)` | `BOOLEAN` | Same, and `body` is the response JSON. |
| `rvbbit.mock_noul(state_substr VARCHAR, instruction_substr VARCHAR, score DOUBLE)` | `BOOLEAN` | Forces a mock noul score. |

## Grammar

Off until `SET active_grammar_extensions = ['rvbbit']`. The full forms, and the ones that did not fit, are in [SYNTAX.md](SYNTAX.md). Each form rewrites to a function on this page.

| Form | Rewrites to |
|---|---|
| `expr MEANS 'criterion'` | `rvbbit.means` |
| `expr MEANS 'criterion' ABOVE n` | `rvbbit.truth(expr, criterion, n)` |
| `expr ABOUT 'topic'` | `rvbbit.about` |
| `expr ABOUT 'topic' ABOVE n` | `rvbbit.about(expr, topic) > n` |
| `expr NEAR 'text'` | `rvbbit.similarity` |
| `expr NEAR 'text' ABOVE n` | `rvbbit.similarity(expr, text) > n` |
| `a SUPPORTS b`, `a CONTRADICTS b`, `a IMPLIES b` | `rvbbit.supports`, `rvbbit.contradicts`, `rvbbit.implies` |
| `SEMANTIC CASE ON ... WHEN ... THEN ... ELSE ... END` | `rvbbit.decision_tree` of `rvbbit.branch` / `rvbbit.leaf`, then `.label` |
| `DECIDE name FOR expr` | `rvbbit.run_tree` |
| `CREATE DECISION TREE name AS ... YES ... NO ...` | `rvbbit.save_tree` of a `branch` / `leaf` tree |

`SEMANTIC CASE` builds the same kind of tree you can write with `branch` and `leaf`. `semantic_case` is the function form of a first-match list. `ABOVE` is not valid on `SUPPORTS`, `CONTRADICTS`, or `IMPLIES`.

`model :=` on `truth`, `truth_score`, `choose`, `decide`, `semantic_case`, `prompt`, `decision_tree`, `decision_tree_batch`, `run_tree`, `embed`, `locate`, and `truth_rank` overrides that call. Catalog operators, aggregates, `similarity`, and `knn_text` / `topics` / `dedupe_groups` / `diff` / `nearest_label` follow the session model. A per-call `model :=` on those is planned.

## Providers

OpenRouter stays the default. A model string is one of three forms. The same rules apply to `rvbbit_decision_model`, `rvbbit_chat_model`, `rvbbit_embed_model`, `rvbbit_vision_model`, and `model :=`.

1. **Raw address.** `http://` or `https://`, then an optional `userinfo@`, then `host` or `[ipv6]`, an optional `:port`, then `/model-id`. The model id is the path with the leading slash removed, so `http://192.168.1.50:8000/org/model` sends model `org/model`. A query string or fragment is an error. Userinfo is the API key; `user:password` uses the password. The key is sent as `Authorization: Bearer` and is never written to `ledger`, `http_log`, or the JSON body. Chat and embeddings use `/v1/chat/completions` and `/v1/embeddings`. Decisions use `POST {origin}/api/alpha/decisions`.
2. **Named provider.** `name:model-id`, where `name` matches `[A-Za-z_][A-Za-z0-9_]*` and no `/` appears before the colon. `gpu:org/model` is provider `gpu` and model `org/model`. `typesafe/jev-1.13` and `typesafe/jev:1.13` stay OpenRouter ids because the slash comes first.
3. **Bare id.** Anything else, including `openai/gpt-6-luna`, stays on OpenRouter.

```sql
CREATE SECRET gpu (
    TYPE rvbbit_provider,
    BASE_URL 'http://3090:8000',
    API 'openai',
    KEY 'optional',
    MAX_CONCURRENCY 2
);
SET rvbbit_embed_model = 'gpu:bge-m3';
SET rvbbit_chat_model = 'gpu:llama';
-- a vLLM or llama.cpp server on that origin
SELECT rvbbit.embed('cancel the order', model := 'gpu:bge-m3');
```

`BASE_URL` is the origin only. `API` is `openai` (the default) or `openrouter`. `KEY` is optional. `MAX_CONCURRENCY` falls back to `rvbbit_max_concurrency`, and each provider has its own cap. `API 'openai'` speaks `/v1/chat/completions` and `/v1/embeddings` and has no decisions endpoint unless `DECISIONS true`, which adds `POST {origin}/api/alpha/decisions`. Pointing a decision or vision call at a provider without that endpoint is an error. A later fallback may answer those decisions through chat with structured output. That hook returns false today.

`API 'openrouter'` uses `/api/v1/chat/completions`, `/api/v1/embeddings`, and `/api/alpha/decisions`. OpenAI-flavored chat omits the OpenRouter `reasoning` field. The cache key includes the provider and the base URL, so two servers that share a model id do not share answers.

```sql
SET rvbbit_decision_model = 'http://192.168.1.50:8000/jev-local';
```

## MCP

There is no agent loop, gateway, or OAuth. Names stay in the `rvbbit` schema so this extension can load beside duckdb_mcp. It does not register `ATTACH ... (TYPE mcp)` or `mcp_call_tool`. Macros from `mcp_wrap` live in their own schema, `mcp_<server>` unless you pass another. `FROM MCP` and `CALL MCP` are grammar, off until `SET active_grammar_extensions = ['rvbbit']`.

### `rvbbit.mcp_attach(name VARCHAR, secret VARCHAR) → VARCHAR`

Connects a `rvbbit_mcp` secret and initializes the server.

```sql
CREATE SECRET gh (
    TYPE rvbbit_mcp,
    TRANSPORT 'http',
    URL 'https://example.test/mcp',
    TOKEN '...',
    READ_TOOLS 'read_*,list_*',
    MUTATE_TOOLS 'delete_*'
);
SELECT rvbbit.mcp_attach('gh', 'gh');
-- attached gh (http, 2025-03-26, 4 tools)
```

`READ_TOOLS` and `MUTATE_TOOLS` also accept a JSON array, `'["read_*","list_*"]'`, or a SQL list, `['read_*', 'list_*']`. A tool with no `readOnlyHint` stays a mutation until one of these lists, or `rvbbit_mcp_read_tools`, names it. A `*` key in that setting applies to every server that has no entry of its own.

Stdio secrets use an absolute `COMMAND`, a list `ARGS`, and a JSON `ENV`. The command must be listed exactly in `rvbbit_mcp_allowed_commands`. One child stays up and is restarted after a crash. stdio is POSIX only. On Windows it raises `stdio local servers aren't supported on Windows yet; use http or sse`. HTTP and legacy SSE run on Windows through the same libcurl client as OpenRouter.

### `rvbbit.mcp_loopback(transport VARCHAR, secret_name VARCHAR) → VARCHAR`

Starts a loopback MCP server on `127.0.0.1` and an ephemeral port, then creates or replaces a temporary `rvbbit_mcp` secret of that name. `transport` is `http` or `sse`. The returned URL is the attach address. The secret's token is a fixed test value and is not written to the ledger or `http_log`. This is the server the SQL tests use so Windows CI can round-trip HTTP and SSE without a network.

### `rvbbit.mcp_detach(name VARCHAR) → BOOLEAN`

Closes the session and, for stdio, reaps the child.

### `rvbbit.mcp_probe(name VARCHAR) → STRUCT(server_name VARCHAR, protocol VARCHAR, latency_ms BIGINT, tool_count BIGINT, transport VARCHAR)`

Refreshes the tool list and returns server info.

### `rvbbit.mcp_servers() → TABLE(name VARCHAR, secret_name VARCHAR, transport VARCHAR, endpoint VARCHAR, protocol VARCHAR, connected BOOLEAN, tool_count BIGINT)`

### `rvbbit.mcp_tools(server VARCHAR) → TABLE(name VARCHAR, description VARCHAR, input_schema VARCHAR, read_only BOOLEAN, destructive BOOLEAN, idempotent BOOLEAN, mode VARCHAR, source VARCHAR)`

`mode` is the effective `read` or `mutate`. `read_only` is that same choice as a boolean. `source` says where it came from:

1. `setting`, when the tool matches `rvbbit_mcp_read_tools`. That forces a read.
2. `secret`, when it matches the secret's `MUTATE_TOOLS`, or else `READ_TOOLS`. A mutate glob wins if both match.
3. `hint`, when the server sent `readOnlyHint`.
4. `default`, when the server sent no hint. That is a mutation.

Globs are exact names or a trailing `*`, as in `read_*`. `READ_TOOLS` and `MUTATE_TOOLS` are a comma string, a JSON array, or a SQL list. `rvbbit_mcp_read_tools` is a JSON object of server name to globs, and `lock_configuration` freezes it. The policy JSON still applies after this choice.

### `rvbbit.mcp_resources(server VARCHAR) → TABLE(uri VARCHAR, name VARCHAR, description VARCHAR, mime_type VARCHAR)`

### `rvbbit.mcp_calls() → TABLE(seq BIGINT, server VARCHAR, tool VARCHAR, mode VARCHAR, is_error BOOLEAN, transport_error VARCHAR, latency_ms BIGINT, idempotency_key VARCHAR, cache_hit BOOLEAN, recorded_at TIMESTAMPTZ)`

The audit log. The same call is also a `ledger()` row with `kind = 'mcp'`. Tokens and env values are not stored.

### `rvbbit.mcp_call(server VARCHAR, tool VARCHAR, args ANY, idempotency_key VARCHAR = NULL) → VARCHAR`

`args` is a JSON string or a struct. The result is JSON `{content, isError, structuredContent}`. `isError` stays a row, not an exception. A transport failure raises and is still logged. `idempotency_key` is logged and sent as `_meta.idempotencyKey`.

### `rvbbit.mcp_text(server VARCHAR, tool VARCHAR, args ANY, idempotency_key VARCHAR = NULL) → VARCHAR`

The text parts of that result.

### `rvbbit.mcp_rows(server VARCHAR, tool VARCHAR, args ANY) → TABLE(...)`

Unwraps a read tool into columns. The tool is called once at bind, and that response freezes the columns and the rows for the scan. A mutation is rejected. Use `mcp_call` for those.

The bind picks a shape in this order:

1. `structuredContent` is an array, or an object with exactly one array field (any name, including `rows`). Object elements become columns. An array of scalars becomes one `value` column. An empty array has no keys, so the column is `value` and there are no rows. Sibling fields next to that one array are not columns.
2. `structuredContent` is an object with no array field. One row, and each field is a column. A nested object is its JSON text. `@modelcontextprotocol/server-filesystem` `list_directory` is this shape: `{"content":"[DIR] docs"}`.
3. Otherwise the `content` blocks are used. That includes an object that holds more than one array. A text block whose text parses as a non-empty JSON array of objects is expanded into those columns. The first such block wins. If none do, there is one row per block, with `idx`, `type`, and `text`, plus `mime_type` and `uri` when any block in that response has them.

The probe is the bind call. A later scan does not call the tool again, so a tool whose shape depends on its arguments keeps the columns from the arguments used at bind.

A read is cached, deduped inside a chunk, and retried. A mutation is never cached, deduped, or retried. `rvbbit_mcp_max_mutations` (default 100) caps mutations per query. Inside `BEGIN`, a mutation errors unless `rvbbit_mcp_allow_in_txn` is true.

Empty `rvbbit_mcp_policy` allows every attached tool. That is the trusted-local model: you trust the SQL session, and the stdio allow-list is the process boundary. A front door such as Quack should set a deny-by-default policy, then `SET lock_configuration = true` so the query cannot widen it:

```sql
SET rvbbit_mcp_policy = '{
  "default": "deny",
  "read": {"gh": ["echo", "get_*"]},
  "mutate": {"gh": ["create_issue"]}
}';
SET rvbbit_mcp_allowed_commands = '/usr/bin/python3';
SET lock_configuration = true;
```

`deny` blocks even when `default` is allow. A server key replaces `*`. A tool pattern may end in `*`. `enable_external_access = false` refuses every MCP call. Attached server names can be stored in `rvbbit_cache_path`. The secret is not copied there.

### `rvbbit.mcp_wrap(server VARCHAR, tool_glob VARCHAR = NULL, schema VARCHAR = NULL) → TABLE(schema VARCHAR, name VARCHAR, kind VARCHAR, tool VARCHAR, mode VARCHAR, arguments VARCHAR)`

Creates one scalar macro and one table macro per tool. `tool_glob` empty means every tool. `schema` defaults to `mcp_<server>`, with other characters turned into `_`. Pass `schema := 'gh'` when the attached server is `gh` to put the macros under that same name. Calling it again replaces macros of the same name.

Required JSON-schema properties are positional parameters. The rest are named parameters defaulting to NULL, and a NULL is left out of the argument object. JSON `string` is `VARCHAR`, `integer` is `BIGINT`, `number` is `DOUBLE`, `boolean` is `BOOLEAN`, and an array of those is a list. An object, or an array of objects, is `JSON`, so a caller can pass a JSON value or `json_object(...)`. `mcp_args` embeds that JSON instead of quoting it.

A read's scalar macro calls `mcp_text` and returns text. Its table macro calls `mcp_rows`. A mutation's scalar returns `STRUCT(result, is_error)` and its table macro returns those two columns, the same row `CALL MCP` returns. Both come from one `mcp_call`. The mode and the policy are applied when the macro runs, not when it is created. Re-wrap after a mode change if you want the other macro shape.

```sql
SELECT * FROM rvbbit.mcp_wrap('gh');
SELECT * FROM rvbbit.mcp_wrap('gh', 'read_*', schema := 'gh');
SELECT mcp_gh.search('cancel', limit := 5);
SELECT * FROM mcp_gh.list_directory('.');
SELECT (mcp_gh.write_note('one')).is_error;
SELECT * FROM mcp_gh.write_note('one');
SELECT mcp_gh.edit_file('readme', edits := '[{"old":"a","new":"b"}]'::JSON);
```

### `rvbbit.mcp_unwrap(server VARCHAR, schema VARCHAR = NULL) → TABLE(schema VARCHAR, name VARCHAR, kind VARCHAR)`

Drops every scalar and table macro in that schema. The schema itself stays. `SELECT * FROM rvbbit.mcp_unwrap(...)` lists what was dropped. `SELECT rvbbit.mcp_unwrap(...)` is the same drop and returns the count.

### `rvbbit.mcp_args(key VARCHAR, value ANY, ...) → VARCHAR`

Builds the JSON object the macros pass as tool arguments. A NULL value is omitted. Numbers and booleans stay JSON numbers and booleans. Lists and structs become arrays and objects. A `JSON` value is parsed and embedded, so it is not quoted a second time.

### `rvbbit.mcp_is_error(result VARCHAR) → BOOLEAN`

True when that JSON has `"isError": true`. `CALL MCP` uses it for the `is_error` column.

## Cost estimate

### `rvbbit.explain_cost(sql VARCHAR) → TABLE(node_type VARCHAR, function VARCHAR, model VARCHAR, arg_source VARCHAR, args_preview VARCHAR, est_rows DOUBLE, cache_hit_rate DOUBLE, est_calls DOUBLE, est_prompt_tokens DOUBLE, est_completion_tokens DOUBLE, est_cost_usd DOUBLE, est_latency_ms DOUBLE, confidence VARCHAR, notes VARCHAR)`

Plans `sql` and estimates rvbbit model and MCP calls without running the statement. Each call is a row. The last row is `TOTAL`.

Two sources fill the numbers:

- **Ledger history.** When that model already has ledger rows, `cache_hit_rate` is hits over rows, and token, cost, and latency are the averages of the non-hit rows. `est_cost_usd` and `est_latency_ms` are NULL when the ledger has no priced call for the model. The estimate does not invent a price.
- **Constant-argument cache probe.** When every argument is a constant, the planner probes the same cache key runtime uses. A hit is 0 calls and a hit rate of 1. A miss is the row estimate and a hit rate of 0, even with an empty ledger. A non-constant call leaves `cache_hit_rate` NULL until the ledger has history.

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

`ESTIMATE <query>` and `EXPLAIN RVBBIT <query>` are the grammar spellings. They are off until `SET active_grammar_extensions = ['rvbbit']`. Plain `EXPLAIN` is unchanged.

The limits are the same ones the README lists. Column text length is unknown, so `characters / 4` only sees constants, and only when the ledger has no token average. `est_rows` is DuckDB's cardinality. A model read from a column is priced as the session default. Retries are not counted. A tree branch with no cached judgment uses probability 0.5. Aggregates are counted by group and batch, not by input row. MCP is an invocation count and is not priced; `mcp_rows` is not called while estimating.

### Grammar

Off until `SET active_grammar_extensions = ['rvbbit']`. With the grammar off, `FROM MCP`, `JOIN MCP`, and `CALL MCP` followed by `server.tool` raise a parser error that names that setting. Both forms use the attached server name, and also the default wrap schema `mcp_<attach name>` when that server is attached. A tool must be in `tools/list`. An unknown server or tool is a parser error.

```sql
SELECT * FROM MCP gh.list_directory(path := '.');
SELECT message FROM MCP mcp_gh.echo(message := 'hi');
SELECT * FROM MCP gh.echo('{"message":"hi"}') AS e;
SELECT * FROM tickets t JOIN MCP gh.echo(message := 'hi') e ON e.message = t.body;
CALL MCP gh.write_note(text := 'one') WITH IDEMPOTENCY 'idem-9';
CALL MCP gh.write_note(text := 'one', idempotency_key := 'idem-9');
```

`FROM MCP` desugars to `mcp_rows`. Arguments are named `name := value`, or one positional JSON string. They are fixed when the statement is bound, so a lateral reference to another table's column is rejected. A join on the result columns is a normal join.

`CALL MCP` desugars to one `mcp_call` and returns `result` and `is_error`. `WITH IDEMPOTENCY 'key'` and `idempotency_key := 'key'` are the same argument. The key is logged and sent as `_meta.idempotencyKey`.

## Settings and the secret

Session settings are in the README settings table. The secret is `CREATE SECRET`:

```sql
CREATE SECRET (
    TYPE openrouter,
    KEY 'sk-or-v1-...',
    BASE_URL 'https://openrouter.ai',
    DECISION_MODEL 'typesafe/jev-1.13',
    CHAT_MODEL 'openai/gpt-6-luna',
    EMBED_MODEL 'mongodb/voyage-4',
    EMBED_DIM 1024
);
```

`KEY` and `API_KEY` are the same slot. Both are redacted. An empty scope is stored as `openrouter`. `rvbbit_ignore_env` skips `OPENROUTER_API_KEY`. A 401 includes OpenRouter's message when the body has one, for example `API key expired`, and never the key.
