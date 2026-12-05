#define DUCKDB_EXTENSION_MAIN

#include "rvbbit_extension.hpp"

#include "engine.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

#include <cmath>

namespace duckdb {
namespace rvbbit {

void RegisterMcpFunctions(ExtensionLoader &loader);

void RegisterDecisionFunctions(ExtensionLoader &loader);
void RegisterEmbeddingFunctions(ExtensionLoader &loader);
void RegisterLlmFunctions(ExtensionLoader &loader);
void RegisterOperatorFunctions(ExtensionLoader &loader);
void RegisterGrammar(ExtensionLoader &loader);

void SetNull(Vector &result, idx_t row) {
	result.SetValue(row, Value(result.GetType()));
}

bool ArgString(const Vector &vec, idx_t row, string &out) {
	auto value = vec.GetValue(row);
	if (value.IsNull()) {
		return false;
	}
	out = StringValue::Get(value);
	return true;
}

ScalarFunction VolatileFun(const string &name, std::initializer_list<FunctionParameter> params, LogicalType ret,
                           scalar_function_t func) {
	ScalarFunction fun(Identifier(name), params, std::move(ret), func);
	fun.SetVolatile();
	fun.SetFallible();
	fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	return fun;
}

unique_ptr<BaseSecret> CreateOpenRouterSecret(ClientContext &, CreateSecretInput &input) {
	vector<string> scope = input.scope.empty() ? vector<string> {"openrouter"} : input.scope;
	auto secret = make_uniq<KeyValueSecret>(std::move(scope), input.type, input.provider, input.name);
	secret->TrySetValue("key", input);
	secret->TrySetValue("api_key", input);
	secret->TrySetValue("base_url", input);
	secret->TrySetValue("decision_model", input);
	secret->TrySetValue("chat_model", input);
	secret->TrySetValue("embed_model", input);
	secret->TrySetValue("embed_dim", input);
	auto key = secret->TryGetValue(Identifier("key"), false);
	if (key.IsNull()) {
		auto api_key = secret->TryGetValue(Identifier("api_key"), false);
		if (!api_key.IsNull()) {
			secret->secret_map[Identifier("key")] = api_key;
		}
	}
	secret->redact_keys.insert(Identifier("key"));
	secret->redact_keys.insert(Identifier("api_key"));
	return std::move(secret);
}

unique_ptr<BaseSecret> CreateProviderSecret(ClientContext &, CreateSecretInput &input) {
	vector<string> scope = input.scope.empty() ? vector<string> {"rvbbit_provider"} : input.scope;
	auto secret = make_uniq<KeyValueSecret>(std::move(scope), input.type, input.provider, input.name);
	secret->TrySetValue("base_url", input);
	secret->TrySetValue("api", input);
	secret->TrySetValue("key", input);
	secret->TrySetValue("api_key", input);
	secret->TrySetValue("max_concurrency", input);
	secret->TrySetValue("decisions", input);
	auto key = secret->TryGetValue(Identifier("key"), false);
	if (key.IsNull()) {
		auto api_key = secret->TryGetValue(Identifier("api_key"), false);
		if (!api_key.IsNull()) {
			secret->secret_map[Identifier("key")] = api_key;
		}
	}
	secret->redact_keys.insert(Identifier("key"));
	secret->redact_keys.insert(Identifier("api_key"));
	return std::move(secret);
}

unique_ptr<BaseSecret> CreateMcpSecret(ClientContext &, CreateSecretInput &input) {
	vector<string> scope = input.scope.empty() ? vector<string> {"rvbbit_mcp"} : input.scope;
	auto secret = make_uniq<KeyValueSecret>(std::move(scope), input.type, input.provider, input.name);
	secret->TrySetValue("transport", input);
	secret->TrySetValue("url", input);
	secret->TrySetValue("token", input);
	secret->TrySetValue("key", input);
	secret->TrySetValue("command", input);
	secret->TrySetValue("args", input);
	secret->TrySetValue("env", input);
	secret->TrySetValue("headers", input);
	secret->TrySetValue("read_tools", input);
	secret->TrySetValue("mutate_tools", input);
	secret->redact_keys.insert(Identifier("token"));
	secret->redact_keys.insert(Identifier("key"));
	secret->redact_keys.insert(Identifier("env"));
	secret->redact_keys.insert(Identifier("headers"));
	return std::move(secret);
}

void RegisterSecret(ExtensionLoader &loader) {
	SecretType secret_type;
	secret_type.name = "openrouter";
	secret_type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	secret_type.default_provider = "config";
	loader.RegisterSecretType(secret_type);

	CreateSecretFunction function;
	function.secret_type = "openrouter";
	function.provider = "config";
	function.function = CreateOpenRouterSecret;
	function.named_parameters["key"] = LogicalType::VARCHAR;
	function.named_parameters["api_key"] = LogicalType::VARCHAR;
	function.named_parameters["base_url"] = LogicalType::VARCHAR;
	function.named_parameters["decision_model"] = LogicalType::VARCHAR;
	function.named_parameters["chat_model"] = LogicalType::VARCHAR;
	function.named_parameters["embed_model"] = LogicalType::VARCHAR;
	function.named_parameters["embed_dim"] = LogicalType::INTEGER;
	loader.RegisterFunction(function);

	SecretType provider_type;
	provider_type.name = "rvbbit_provider";
	provider_type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	provider_type.default_provider = "config";
	loader.RegisterSecretType(provider_type);

	CreateSecretFunction provider;
	provider.secret_type = "rvbbit_provider";
	provider.provider = "config";
	provider.function = CreateProviderSecret;
	provider.named_parameters["base_url"] = LogicalType::VARCHAR;
	provider.named_parameters["api"] = LogicalType::VARCHAR;
	provider.named_parameters["key"] = LogicalType::VARCHAR;
	provider.named_parameters["api_key"] = LogicalType::VARCHAR;
	provider.named_parameters["max_concurrency"] = LogicalType::INTEGER;
	provider.named_parameters["decisions"] = LogicalType::BOOLEAN;
	loader.RegisterFunction(provider);

	SecretType mcp_type;
	mcp_type.name = "rvbbit_mcp";
	mcp_type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	mcp_type.default_provider = "config";
	loader.RegisterSecretType(mcp_type);

	CreateSecretFunction mcp;
	mcp.secret_type = "rvbbit_mcp";
	mcp.provider = "config";
	mcp.function = CreateMcpSecret;
	mcp.named_parameters["transport"] = LogicalType::VARCHAR;
	mcp.named_parameters["url"] = LogicalType::VARCHAR;
	mcp.named_parameters["token"] = LogicalType::VARCHAR;
	mcp.named_parameters["key"] = LogicalType::VARCHAR;
	mcp.named_parameters["command"] = LogicalType::VARCHAR;
	mcp.named_parameters["args"] = LogicalType::LIST(LogicalType::VARCHAR);
	mcp.named_parameters["env"] = LogicalType::VARCHAR;
	mcp.named_parameters["headers"] = LogicalType::VARCHAR;
	mcp.named_parameters["read_tools"] = LogicalType::VARCHAR;
	mcp.named_parameters["mutate_tools"] = LogicalType::VARCHAR;
	loader.RegisterFunction(mcp);
}

void VersionFunction(DataChunk &args, ExpressionState &, Vector &result) {
	for (idx_t row = 0; row < args.size(); row++) {
		result.SetValue(row, Value(EXTENSION_VERSION));
	}
}

void KeySourceFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	auto source = ResolveProvider(context, LoadSettings(context)).key_source;
	for (idx_t row = 0; row < args.size(); row++) {
		result.SetValue(row, Value(source));
	}
}

void BoolSettingFunction(DataChunk &args, ExpressionState &state, Vector &result, bool (*probe)(ClientContext &)) {
	auto value = probe(state.GetContext());
	for (idx_t row = 0; row < args.size(); row++) {
		result.SetValue(row, Value::BOOLEAN(value));
	}
}

void CachePurgeFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	CachePurge(state.GetContext());
	for (idx_t row = 0; row < args.size(); row++) {
		result.SetValue(row, Value::BOOLEAN(true));
	}
}

void CacheClearFunction(DataChunk &args, ExpressionState &, Vector &result) {
	CacheClearMemory();
	for (idx_t row = 0; row < args.size(); row++) {
		result.SetValue(row, Value::BOOLEAN(true));
	}
}

void MaxPostBatchFunction(DataChunk &args, ExpressionState &, Vector &result) {
	auto value = Value::BIGINT(MaxPostBatch());
	for (idx_t row = 0; row < args.size(); row++) {
		result.SetValue(row, value);
	}
}

void DiagTraceFunction(DataChunk &args, ExpressionState &, Vector &result) {
	auto value = Value(DiagTrace());
	for (idx_t row = 0; row < args.size(); row++) {
		result.SetValue(row, value);
	}
}

void HttpResetFunction(DataChunk &args, ExpressionState &, Vector &result) {
	HttpLogReset();
	for (idx_t row = 0; row < args.size(); row++) {
		result.SetValue(row, Value::BOOLEAN(true));
	}
}

void MockResetFunction(DataChunk &args, ExpressionState &, Vector &result) {
	MockReset();
	for (idx_t row = 0; row < args.size(); row++) {
		result.SetValue(row, Value::BOOLEAN(true));
	}
}

void MockFailFunction(DataChunk &args, ExpressionState &, Vector &result) {
	for (idx_t row = 0; row < args.size(); row++) {
		if (args.data[0].GetValue(row).IsNull() || args.data[1].GetValue(row).IsNull()) {
			SetNull(result, row);
			continue;
		}
		MockFailNext(args.data[0].GetValue(row).GetValue<int32_t>(), args.data[1].GetValue(row).GetValue<int32_t>());
		result.SetValue(row, Value::BOOLEAN(true));
	}
}

void MockFailBodyFunction(DataChunk &args, ExpressionState &, Vector &result) {
	for (idx_t row = 0; row < args.size(); row++) {
		string body;
		if (args.data[0].GetValue(row).IsNull() || args.data[1].GetValue(row).IsNull() ||
		    !ArgString(args.data[2], row, body)) {
			SetNull(result, row);
			continue;
		}
		MockFailNext(args.data[0].GetValue(row).GetValue<int32_t>(), args.data[1].GetValue(row).GetValue<int32_t>(),
		             std::move(body));
		result.SetValue(row, Value::BOOLEAN(true));
	}
}

void MockNoulFunction(DataChunk &args, ExpressionState &, Vector &result) {
	for (idx_t row = 0; row < args.size(); row++) {
		string state_text;
		string predicate;
		if (!ArgString(args.data[0], row, state_text) || !ArgString(args.data[1], row, predicate) ||
		    args.data[2].GetValue(row).IsNull()) {
			SetNull(result, row);
			continue;
		}
		MockNoul(std::move(state_text), std::move(predicate), args.data[2].GetValue(row).GetValue<double>());
		result.SetValue(row, Value::BOOLEAN(true));
	}
}

struct LogState : public GlobalTableFunctionState {
	vector<HttpLogRow> rows;
	idx_t offset = 0;
};

unique_ptr<FunctionData> HttpLogBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                     vector<Identifier> &names) {
	names = {Identifier("seq"), Identifier("kind"), Identifier("url"), Identifier("status"), Identifier("body")};
	return_types = {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER,
	                LogicalType::VARCHAR};
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> HttpLogInit(ClientContext &, TableFunctionInitInput &) {
	auto state = make_uniq<LogState>();
	state->rows = HttpLogSnapshot();
	return std::move(state);
}

void HttpLogScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LogState>();
	idx_t count = 0;
	while (state.offset < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = state.rows[state.offset++];
		output.data[0].SetValue(count, Value::BIGINT(row.seq));
		output.data[1].SetValue(count, Value(row.kind));
		output.data[2].SetValue(count, Value(row.url));
		output.data[3].SetValue(count, Value::INTEGER(row.status));
		output.data[4].SetValue(count, Value(row.body));
		count++;
	}
		output.SetCardinalityUnsafe(count);
}

struct StatsState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<FunctionData> StatsBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                   vector<Identifier> &names) {
	names = {Identifier("hits"), Identifier("misses"), Identifier("l2_hits"), Identifier("entries"),
	         Identifier("http_calls")};
	return_types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT,
	                LogicalType::BIGINT};
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> StatsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<StatsState>();
}

void StatsScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<StatsState>();
	if (state.done) {
		output.SetCardinalityUnsafe(0);
		return;
	}
	int64_t hits = 0;
	int64_t misses = 0;
	int64_t l2_hits = 0;
	int64_t entries = 0;
	int64_t http_calls = 0;
	CacheStats(hits, misses, l2_hits, entries, http_calls);
	output.data[0].SetValue(0, Value::BIGINT(hits));
	output.data[1].SetValue(0, Value::BIGINT(misses));
	output.data[2].SetValue(0, Value::BIGINT(l2_hits));
	output.data[3].SetValue(0, Value::BIGINT(entries));
	output.data[4].SetValue(0, Value::BIGINT(http_calls));
	output.SetCardinalityUnsafe(1);
	state.done = true;
}

struct LedgerState : public GlobalTableFunctionState {
	vector<LedgerRow> rows;
	idx_t offset = 0;
};

unique_ptr<FunctionData> LedgerBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                    vector<Identifier> &names) {
	names = {Identifier("seq"),
	         Identifier("kind"),
	         Identifier("model"),
	         Identifier("endpoint"),
	         Identifier("prompt_tokens"),
	         Identifier("completion_tokens"),
	         Identifier("cost"),
	         Identifier("cache_hit"),
	         Identifier("latency_ms"),
	         Identifier("status"),
	         Identifier("recorded_at"), Identifier("provider"), Identifier("base_host")};
	return_types = {LogicalType::BIGINT,  LogicalType::VARCHAR,   LogicalType::VARCHAR, LogicalType::VARCHAR,
	                LogicalType::BIGINT,  LogicalType::BIGINT,    LogicalType::DECIMAL(18, 9), LogicalType::BOOLEAN,
	                LogicalType::BIGINT,  LogicalType::INTEGER,   LogicalType::TIMESTAMP_TZ, LogicalType::VARCHAR,
	                LogicalType::VARCHAR};
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> LedgerInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<LedgerState>();
	state->rows = LedgerSnapshot(context);
	return std::move(state);
}

void LedgerScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LedgerState>();
	idx_t count = 0;
	while (state.offset < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = state.rows[state.offset++];
		output.data[0].SetValue(count, Value::BIGINT(row.seq));
		output.data[1].SetValue(count, Value(row.kind));
		output.data[2].SetValue(count, Value(row.model));
		output.data[3].SetValue(count, Value(row.endpoint));
		output.data[4].SetValue(count, Value::BIGINT(row.prompt_tokens));
		output.data[5].SetValue(count, Value::BIGINT(row.completion_tokens));
		output.data[6].SetValue(count, Value::DECIMAL(row.cost_nano, 18, 9));
		output.data[7].SetValue(count, Value::BOOLEAN(row.cache_hit));
		output.data[8].SetValue(count, Value::BIGINT(row.latency_ms));
		output.data[9].SetValue(count, Value::INTEGER(row.status));
		if (row.recorded_at == 0) {
			output.data[10].SetValue(count, Value(LogicalType::TIMESTAMP));
		} else {
			output.data[10].SetValue(count, Value::TIMESTAMPTZ(timestamp_tz_t(row.recorded_at)));
		}
		output.data[11].SetValue(count, Value(row.provider));
		output.data[12].SetValue(count, Value(row.base_host));
		count++;
	}
	output.SetCardinalityUnsafe(count);
}

struct SpendState : public GlobalTableFunctionState {
	bool done = false;
	SpendSummary summary;
};

unique_ptr<FunctionData> SpendBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                   vector<Identifier> &names) {
	names = {Identifier("requests"),     Identifier("http_requests"), Identifier("cache_hits"),
	         Identifier("prompt_tokens"), Identifier("completion_tokens"), Identifier("cost")};
	return_types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT,
	                LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::DECIMAL(18, 9)};
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> SpendInit(ClientContext &context, TableFunctionInitInput &) {
	auto state = make_uniq<SpendState>();
	state->summary = SpendSnapshot(context);
	return std::move(state);
}

void SpendScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<SpendState>();
	if (state.done) {
		output.SetCardinalityUnsafe(0);
		return;
	}
	state.done = true;
	output.data[0].SetValue(0, Value::BIGINT(state.summary.requests));
	output.data[1].SetValue(0, Value::BIGINT(state.summary.http_requests));
	output.data[2].SetValue(0, Value::BIGINT(state.summary.cache_hits));
	output.data[3].SetValue(0, Value::BIGINT(state.summary.prompt_tokens));
	output.data[4].SetValue(0, Value::BIGINT(state.summary.completion_tokens));
	output.data[5].SetValue(0, Value::DECIMAL(state.summary.cost_nano, 18, 9));
	output.SetCardinalityUnsafe(1);
}

void LedgerResetFunction(DataChunk &, ExpressionState &state, Vector &result) {
	LedgerReset(state.GetContext());
	result.SetValue(0, Value::BOOLEAN(true));
}

void RegisterSupport(ExtensionLoader &loader) {
	loader.RegisterFunction(VolatileFun("version", {}, LogicalType::VARCHAR, VersionFunction));
	loader.RegisterFunction(VolatileFun("key_source", {}, LogicalType::VARCHAR, KeySourceFunction));
	loader.RegisterFunction(VolatileFun("secret_configured", {}, LogicalType::BOOLEAN,
	                                    [](DataChunk &args, ExpressionState &state, Vector &result) {
		                                    BoolSettingFunction(args, state, result, [](ClientContext &context) {
			                                    return ResolveProvider(context, LoadSettings(context)).key_source !=
			                                           "none";
		                                    });
	                                    }));
	loader.RegisterFunction(VolatileFun("grammar_registered", {}, LogicalType::BOOLEAN,
	                                    [](DataChunk &args, ExpressionState &state, Vector &result) {
		                                    BoolSettingFunction(args, state, result,
		                                                        [](ClientContext &) { return GrammarRegistered(); });
	                                    }));
	loader.RegisterFunction(VolatileFun("cache_purge", {}, LogicalType::BOOLEAN, CachePurgeFunction));
	loader.RegisterFunction(VolatileFun("cache_clear_memory", {}, LogicalType::BOOLEAN, CacheClearFunction));
	loader.RegisterFunction(VolatileFun("http_log_reset", {}, LogicalType::BOOLEAN, HttpResetFunction));
	loader.RegisterFunction(VolatileFun("max_post_batch", {}, LogicalType::BIGINT, MaxPostBatchFunction));
	loader.RegisterFunction(VolatileFun("debug_trace", {}, LogicalType::VARCHAR, DiagTraceFunction));
	loader.RegisterFunction(VolatileFun("mock_reset", {}, LogicalType::BOOLEAN, MockResetFunction));
	ScalarFunctionSet mock_fail(Identifier("mock_fail_next"));
	mock_fail.AddFunction(VolatileFun(
	    "mock_fail_next",
	    {FunctionParameter("count", LogicalType::INTEGER), FunctionParameter("status", LogicalType::INTEGER)},
	    LogicalType::BOOLEAN, MockFailFunction));
	mock_fail.AddFunction(VolatileFun(
	    "mock_fail_next",
	    {FunctionParameter("count", LogicalType::INTEGER), FunctionParameter("status", LogicalType::INTEGER),
	     FunctionParameter("body", LogicalType::VARCHAR)},
	    LogicalType::BOOLEAN, MockFailBodyFunction));
	loader.RegisterFunction(mock_fail);
	loader.RegisterFunction(VolatileFun(
	    "mock_noul",
	    {FunctionParameter("state_substr", LogicalType::VARCHAR),
	     FunctionParameter("instruction_substr", LogicalType::VARCHAR),
	     FunctionParameter("score", LogicalType::DOUBLE)},
	    LogicalType::BOOLEAN, MockNoulFunction));

	TableFunction http_log(Identifier("http_log"), {}, HttpLogScan, HttpLogBind, HttpLogInit);
	loader.RegisterFunction(http_log);
	TableFunction cache_stats(Identifier("cache_stats"), {}, StatsScan, StatsBind, StatsInit);
	loader.RegisterFunction(cache_stats);
	TableFunction ledger(Identifier("ledger"), {}, LedgerScan, LedgerBind, LedgerInit);
	loader.RegisterFunction(ledger);
	TableFunction spend(Identifier("spend"), {}, SpendScan, SpendBind, SpendInit);
	loader.RegisterFunction(spend);
	loader.RegisterFunction(VolatileFun("ledger_reset", {}, LogicalType::BOOLEAN, LedgerResetFunction));
}

} // namespace rvbbit

void LoadInternal(ExtensionLoader &loader) {
	loader.SetDescription("rvbbit semantic SQL for DuckDB: OpenRouter decisions, lazy decision trees, and LLM "
	                      "operators. Grammar sugar is opt-in.");
	loader.UseDedicatedSchemaForExtension();
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption(Identifier("rvbbit_transport"), "live or mock. mock serves SQLLogicTests without a key.",
	                          LogicalType::VARCHAR, Value("live"));
	config.AddExtensionOption(Identifier("rvbbit_max_concurrency"),
	                          "Process-wide cap on in-flight OpenRouter HTTP requests.", LogicalType::INTEGER,
	                          Value::INTEGER(8));
	config.AddExtensionOption(Identifier("rvbbit_cache_path"),
	                          "Optional DuckDB file for the judgment cache, named trees, and the usage ledger.",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption(Identifier("rvbbit_base_url"),
	                          "OpenRouter origin, or another gateway that speaks the same paths. Empty uses the secret "
	                          "or https://openrouter.ai.",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption(Identifier("rvbbit_decision_model"),
	                          "Overrides the Jev model. A bare id stays on OpenRouter. name:model uses a "
	                          "rvbbit_provider secret. http(s)://host:port/model is a raw address. Empty uses the "
	                          "secret or typesafe/jev-1.13.",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption(Identifier("rvbbit_chat_model"),
	                          "Overrides the chat model. Same address forms as rvbbit_decision_model. Empty uses the "
	                          "secret or openai/gpt-6-luna.",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption(Identifier("rvbbit_embed_model"),
	                          "Overrides the embeddings model. A bare id stays on OpenRouter. name:model uses a "
	                          "rvbbit_provider secret. http(s)://host:port/model is a raw address. Empty uses the "
	                          "secret or voyageai/voyage-4.",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption(Identifier("rvbbit_vision_model"),
	                          "Overrides locate's model. Empty keeps typesafe/jev-1.14 on OpenRouter. Same address "
	                          "forms as the other model settings.",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption(Identifier("rvbbit_embed_dim"),
	                          "Embedding length. 0 uses the secret or 1024 (voyage-4). Must match the model.",
	                          LogicalType::INTEGER, Value::INTEGER(0));
	config.AddExtensionOption(Identifier("rvbbit_cache_size"), "In-memory LRU capacity.", LogicalType::INTEGER,
	                          Value::INTEGER(10000));
	config.AddExtensionOption(Identifier("rvbbit_max_retries"), "Extra attempts after a 429 or 5xx response.",
	                          LogicalType::INTEGER, Value::INTEGER(3));
	config.AddExtensionOption(Identifier("rvbbit_retry_base_ms"), "First backoff delay. Later attempts double it.",
	                          LogicalType::INTEGER, Value::INTEGER(200));
	config.AddExtensionOption(Identifier("rvbbit_ignore_env"),
	                          "When true, OPENROUTER_API_KEY is not a fallback. Tests use this.", LogicalType::BOOLEAN,
	                          Value::BOOLEAN(false));
	config.AddExtensionOption(Identifier("rvbbit_reasoning"),
	                          "Chat reasoning control: disabled (default, {enabled:false}), none, minimal, low, "
	                          "medium, high, or enabled.",
	                          LogicalType::VARCHAR, Value("disabled"));
	config.AddExtensionOption(Identifier("rvbbit_timeout_sec"), "HTTP timeout for one OpenRouter POST.",
	                          LogicalType::INTEGER, Value::INTEGER(60));
	config.AddExtensionOption(Identifier("rvbbit_tls_verify"),
	                          "Verify TLS certificates. Tests against a local mock set this to false.",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(true));
	config.AddExtensionOption(Identifier("rvbbit_mcp_allowed_commands"),
	                          "Comma-separated absolute paths allowed for stdio MCP servers. Empty denies every "
	                          "stdio command. Locked by lock_configuration.",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption(Identifier("rvbbit_mcp_policy"),
	                          "JSON allow/deny policy, or a path to a JSON file, for MCP reads and mutations. Empty "
	                          "allows every attached tool. Locked by lock_configuration.",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption(Identifier("rvbbit_mcp_max_mutations"),
	                          "Maximum MCP mutations in one query. Locked by lock_configuration.",
	                          LogicalType::INTEGER, Value::INTEGER(100));
	config.AddExtensionOption(Identifier("rvbbit_mcp_allow_in_txn"),
	                          "Allow MCP mutations inside an explicit transaction. Locked by lock_configuration.",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false));
	config.AddExtensionOption(Identifier("rvbbit_mcp_server_concurrency"),
	                          "In-flight HTTP MCP calls per attached server. stdio stays at one. Locked by "
	                          "lock_configuration.",
	                          LogicalType::INTEGER, Value::INTEGER(4));
	config.AddExtensionOption(
	    Identifier("rvbbit_mcp_read_tools"),
	    "JSON object of server name to tool globs, such as {\"gh\":[\"read_*\"]}. A match forces that tool to be a "
	    "read, ahead of the secret and the server hint. Locked by lock_configuration.",
	    LogicalType::VARCHAR, Value(""));

	rvbbit::RegisterSecret(loader);
	rvbbit::RegisterSupport(loader);
	rvbbit::RegisterDecisionFunctions(loader);
	rvbbit::RegisterEmbeddingFunctions(loader);
	rvbbit::RegisterLlmFunctions(loader);
	rvbbit::RegisterOperatorFunctions(loader);
	rvbbit::RegisterGrammar(loader);
	rvbbit::RegisterMcpFunctions(loader);
}

void RvbbitExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string RvbbitExtension::Name() {
	return "rvbbit";
}

std::string RvbbitExtension::Version() const {
#ifdef EXT_VERSION_RVBBIT
	return EXT_VERSION_RVBBIT;
#else
	return rvbbit::EXTENSION_VERSION;
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(rvbbit, loader) {
	duckdb::LoadInternal(loader);
}

}
