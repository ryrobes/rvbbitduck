#include "engine.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace duckdb {
namespace rvbbit {

namespace {

string Trim(string value) {
	auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
	value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
	value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
	return value;
}

bool ArgString(const Vector &vec, idx_t row, string &out) {
	auto value = vec.GetValue(row);
	if (value.IsNull()) {
		return false;
	}
	out = StringValue::Get(value);
	return true;
}

void SetNull(Vector &result, idx_t row) {
	result.SetValue(row, Value(result.GetType()));
}

Json Message(const string &role, const string &content) {
	Json message = Json::Object();
	message.Set("role", Json::String(role));
	message.Set("content", Json::String(content));
	return message;
}

string ChatBody(const string &model, const string &system, const string &user, int max_tokens, const string &reasoning,
                bool include_reasoning) {
	Json messages = Json::Array();
	messages.arr.push_back(Message("system", system));
	messages.arr.push_back(Message("user", user));
	Json body = Json::Object();
	body.Set("model", Json::String(model));
	body.Set("messages", std::move(messages));
	body.Set("temperature", Json::Number(0));
	body.Set("max_tokens", Json::Number(max_tokens));
	if (include_reasoning) {
		SetReasoning(body, reasoning);
	}
	return body.Dump();
}

string ChatCacheKey(const ResolvedTarget &target, const string &body) {
	return Md5Hex("chat\n" + target.Scope() + "\n" + body);
}

string ChatContent(const string &response, string &error) {
	try {
		auto json = Json::Parse(response);
		auto choices = json.Find("choices");
		if (!choices || !choices->IsArray() || choices->arr.empty()) {
			error = "chat response has no choices";
			return "";
		}
		auto message = choices->arr[0].Find("message");
		auto content = message ? message->Find("content") : nullptr;
		if (!content || content->IsNull() || !content->IsString() || Trim(content->str).empty()) {
			error = "chat response content was empty";
			return "";
		}
		error.clear();
		return Trim(content->str);
	} catch (const std::exception &ex) {
		error = ex.what();
		return "";
	}
}

enum class ChatParser : uint8_t { YES_NO, SCORE, TEXT };

struct ChatJob {
	idx_t row = 0;
	string body;
	ChatParser parser = ChatParser::TEXT;
};

string ApplyParser(ChatParser parser, const string &content, bool &ok) {
	ok = true;
	if (parser == ChatParser::YES_NO) {
		auto lower = content;
		for (auto &ch : lower) {
			ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
		}
		if (lower == "yes" || lower == "true") {
			return "true";
		}
		if (lower == "no" || lower == "false") {
			return "false";
		}
		ok = false;
		return "";
	}
	if (parser == ChatParser::SCORE) {
		try {
			size_t used = 0;
			double score = std::stod(content, &used);
			if (used == 0 || !std::isfinite(score) || score < 0 || score > 1) {
				ok = false;
				return "";
			}
			return std::to_string(score);
		} catch (const std::exception &) {
			ok = false;
			return "";
		}
	}
	if (content == "NULL") {
		ok = false;
		return "";
	}
	return content;
}

unordered_map<string, string> ResolveChats(ClientContext &context, const vector<string> &bodies,
                                             const ResolvedTarget &target) {
	unordered_map<string, string> resolved;
	vector<string> missing;
	for (auto &body : bodies) {
		if (resolved.find(body) != resolved.end() || std::find(missing.begin(), missing.end(), body) != missing.end()) {
			continue;
		}
		string cached;
		if (CacheGet(context, ChatCacheKey(target, body), cached)) {
			RecordCacheHit(context, "chat", RequestModel(body), target.provider, target.host);
			resolved[body] = std::move(cached);
		} else {
			missing.push_back(body);
		}
	}
	if (!missing.empty()) {
		auto fetched = FetchPost(context, "chat", missing, target);
		vector<string> retry;
		for (idx_t i = 0; i < missing.size(); i++) {
			if (!fetched[i].ok) {
				continue;
			}
			string error;
			auto content = ChatContent(fetched[i].body, error);
			if (!error.empty() || content.empty()) {
				retry.push_back(missing[i]);
				continue;
			}
			CachePut(context, ChatCacheKey(target, missing[i]), content);
			resolved[missing[i]] = content;
		}
		if (!retry.empty()) {
			auto again = FetchPost(context, "chat", retry, target);
			for (idx_t i = 0; i < retry.size(); i++) {
				if (i >= again.size() || !again[i].ok) {
					continue;
				}
				string error;
				auto content = ChatContent(again[i].body, error);
				if (!error.empty() || content.empty()) {
					throw InvalidInputException(
					    "chat response content was empty. rvbbit_reasoning defaults to disabled so the token budget is not spent on reasoning.");
				}
				CachePut(context, ChatCacheKey(target, retry[i]), content);
				resolved[retry[i]] = content;
			}
		}
	}
	return resolved;
}

void RunChat(DataChunk &args, ExpressionState &state, Vector &result, ChatParser parser, idx_t input_columns,
             const std::function<string(const vector<string> &, int &)> &prompt) {
	auto &context = state.GetContext();
	vector<string> bodies(args.size());
	vector<char> live(args.size(), 0);
	for (idx_t row = 0; row < args.size(); row++) {
		vector<string> inputs;
		bool any_null = false;
		for (idx_t col = 0; col < input_columns && col < args.ColumnCount(); col++) {
			string value;
			if (!ArgString(args.data[col], row, value)) {
				any_null = true;
				break;
			}
			inputs.push_back(std::move(value));
		}
		if (any_null) {
			SetNull(result, row);
			continue;
		}
		int max_tokens = 64;
		auto user = prompt(inputs, max_tokens);
		string system = inputs.back();
		inputs.pop_back();
		(void)inputs;
		bodies[row] = user;
		live[row] = 1;
		(void)system;
		(void)max_tokens;
	}
	// The prompt lambda returns the full request body. Rebuild cleanly below.
	live.assign(args.size(), 0);
	for (idx_t row = 0; row < args.size(); row++) {
		vector<string> inputs;
		bool any_null = false;
		for (idx_t col = 0; col < input_columns && col < args.ColumnCount(); col++) {
			string value;
			if (!ArgString(args.data[col], row, value)) {
				any_null = true;
				break;
			}
			if (Trim(value).empty() && col == 0) {
				any_null = true;
				break;
			}
			inputs.push_back(std::move(value));
		}
		if (any_null) {
			SetNull(result, row);
			continue;
		}
		int max_tokens = 64;
		bodies[row] = prompt(inputs, max_tokens);
		// prompt returns the user text. Pair it with a system prompt stashed in max_tokens' sibling via a convention:
		// the returned string is "system\n\x1euser" so one function builds both.
		live[row] = 1;
	}
	struct ChatBatch {
		ResolvedTarget target;
		vector<idx_t> rows;
	};
	vector<ChatBatch> batches;
	vector<string> requests(args.size());
	for (idx_t row = 0; row < args.size(); row++) {
		if (!live[row]) {
			continue;
		}
		auto split = bodies[row].find("\n\x1e");
		if (split == string::npos) {
			SetNull(result, row);
			live[row] = 0;
			continue;
		}
		auto system = bodies[row].substr(0, split);
		auto user = bodies[row].substr(split + 2);
		auto max_pos = user.rfind("\n\x1f");
		int max_tokens = 64;
		if (max_pos != string::npos) {
			max_tokens = std::stoi(user.substr(max_pos + 2));
			user = user.substr(0, max_pos);
		}
		string model_override;
		if (input_columns < args.ColumnCount() && !args.data[input_columns].GetValue(row).IsNull()) {
			model_override = Trim(StringValue::Get(args.data[input_columns].GetValue(row)));
		}
		auto target = ResolveRole(context, "chat", model_override);
		requests[row] = ChatBody(target.model_id, system, user, max_tokens, LoadSettings(context).reasoning,
		                         target.api != "openai");
		bool found = false;
		for (auto &batch : batches) {
			if (batch.target.provider == target.provider && batch.target.base_url == target.base_url &&
			    batch.target.model_id == target.model_id) {
				batch.rows.push_back(row);
				found = true;
				break;
			}
		}
		if (!found) {
			ChatBatch batch;
			batch.target = std::move(target);
			batch.rows.push_back(row);
			batches.push_back(std::move(batch));
		}
	}
	unordered_map<string, string> resolved;
	for (auto &batch : batches) {
		vector<string> needed;
		for (auto row : batch.rows) {
			needed.push_back(requests[row]);
		}
		auto part = ResolveChats(context, needed, batch.target);
		for (auto &entry : part) {
			resolved[entry.first] = std::move(entry.second);
		}
	}
	for (idx_t row = 0; row < args.size(); row++) {
		if (!live[row]) {
			continue;
		}
		auto found = resolved.find(requests[row]);
		if (found == resolved.end()) {
			SetNull(result, row);
			continue;
		}
		bool ok = false;
		auto parsed = ApplyParser(parser, found->second, ok);
		if (!ok) {
			SetNull(result, row);
			continue;
		}
		if (result.GetType().id() == LogicalTypeId::BOOLEAN) {
			result.SetValue(row, Value::BOOLEAN(parsed == "true"));
		} else if (result.GetType().id() == LogicalTypeId::DOUBLE) {
			result.SetValue(row, Value::DOUBLE(std::stod(parsed)));
		} else {
			result.SetValue(row, Value(parsed));
		}
	}
}

string Pack(const string &system, const string &user, int max_tokens) {
	return system + "\n\x1e" + user + "\n\x1f" + std::to_string(max_tokens);
}

void PromptFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	RunChat(args, state, result, ChatParser::TEXT, 2, [](const vector<string> &inputs, int &) {
		return Pack("You follow the instruction exactly. Return only the requested answer, with no preamble.",
		            "INSTRUCTION: " + inputs[1] + "\n\nTEXT: " + inputs[0], 800);
	});
}

ScalarFunction VolatileFun(const string &name, std::initializer_list<FunctionParameter> params, LogicalType ret,
                           scalar_function_t func) {
	ScalarFunction fun(Identifier(name), params, std::move(ret), func);
	fun.SetVolatile();
	fun.SetFallible();
	fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	return fun;
}

} // namespace

void RegisterLlmFunctions(ExtensionLoader &loader) {
	loader.RegisterFunction(VolatileFun(
	    "prompt",
	    {FunctionParameter("text", LogicalType::VARCHAR), FunctionParameter("instruction", LogicalType::VARCHAR),
	     FunctionParameter("model", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))},
	    LogicalType::VARCHAR, PromptFunction));
}

ExplainProbe ProbePromptFunction(ClientContext &context, const vector<ExplainArg> &args) {
	ExplainProbe probe;
	probe.kind = "chat";
	probe.invocations = 1;
	try {
		string model;
		if (args.size() > 2 && !args[2].constant) {
			probe.note = "runtime model comes from a column";
		} else if (args.size() > 2 && args[2].constant && !args[2].value.IsNull() &&
		           args[2].value.type().id() == LogicalTypeId::VARCHAR) {
			model = Trim(StringValue::Get(args[2].value));
		}
		string text;
		string instruction;
		bool exact = args.size() > 1 && args[0].constant && args[1].constant && !args[0].value.IsNull() &&
		             !args[1].value.IsNull() && args[0].value.type().id() == LogicalTypeId::VARCHAR &&
		             args[1].value.type().id() == LogicalTypeId::VARCHAR;
		if (exact) {
			text = StringValue::Get(args[0].value);
			instruction = StringValue::Get(args[1].value);
			exact = !Trim(text).empty();
		}
		auto target = ResolveRole(context, "chat", model);
		probe.model = target.model_id;
		if (!exact) {
			double chars = 0;
			if (args.size() > 0 && args[0].constant && !args[0].value.IsNull() &&
			    args[0].value.type().id() == LogicalTypeId::VARCHAR) {
				chars += static_cast<double>(StringValue::Get(args[0].value).size());
			}
			if (args.size() > 1 && args[1].constant && !args[1].value.IsNull() &&
			    args[1].value.type().id() == LogicalTypeId::VARCHAR) {
				chars += static_cast<double>(StringValue::Get(args[1].value).size());
			}
			probe.prompt_chars = chars;
			return probe;
		}
		string system = "You follow the instruction exactly. Return only the requested answer, with no preamble.";
		string user = "INSTRUCTION: " + instruction + "\n\nTEXT: " + text;
		auto body = ChatBody(target.model_id, system, user, 800, LoadSettings(context).reasoning, target.api != "openai");
		string payload;
		probe.exact = true;
		probe.cached = CacheGet(context, ChatCacheKey(target, body), payload);
		probe.prompt_chars = static_cast<double>(system.size() + user.size());
		probe.note = probe.cached ? "cache key hit" : (probe.note.empty() ? "cache key miss" : probe.note + "; cache key miss");
	} catch (const std::exception &ex) {
		probe.exact = false;
		probe.note = ex.what();
	}
	return probe;
}

} // namespace rvbbit
} // namespace duckdb
