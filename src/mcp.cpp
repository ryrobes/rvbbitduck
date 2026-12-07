#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "engine.hpp"
#include "json_mini.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>

#if !defined(__EMSCRIPTEN__)
#include <curl/curl.h>
#endif

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "stdio_spawn.h"
#endif

namespace duckdb {
namespace rvbbit {

namespace {

const char *MCP_PROTOCOL = "2025-03-26";

string Trim(string value) {
	while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
		value.erase(value.begin());
	}
	while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
		value.pop_back();
	}
	return value;
}

string Lower(string value) {
	for (auto &ch : value) {
		ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	}
	return value;
}

void RefuseWasm() {
#if defined(__EMSCRIPTEN__)
	throw InvalidInputException("rvbbit MCP is not available in this WASM build");
#endif
}

// stdio still needs a POSIX process. HTTP and SSE use libcurl on Windows.
void RefuseStdioPlatform() {
#if defined(__EMSCRIPTEN__)
	throw InvalidInputException("rvbbit MCP is not available in this WASM build");
#elif defined(_WIN32)
	throw InvalidInputException(
	    "rvbbit: stdio local servers aren't supported on Windows yet; use http or sse");
#endif
}

void RefuseExternal(ClientContext &context) {
	RefuseWasm();
	if (!Settings::Get<EnableExternalAccessSetting>(context)) {
		throw InvalidInputException("rvbbit: MCP is disabled because enable_external_access is false");
	}
}

string SettingText(ClientContext &context, const char *name) {
	Value value;
	if (!context.TryGetCurrentSetting(Identifier(name), value) || value.IsNull()) {
		return "";
	}
	return Trim(value.ToString());
}

int32_t SettingInt(ClientContext &context, const char *name, int32_t fallback) {
	Value value;
	if (!context.TryGetCurrentSetting(Identifier(name), value) || value.IsNull()) {
		return fallback;
	}
	return value.GetValue<int32_t>();
}

bool SettingBool(ClientContext &context, const char *name, bool fallback) {
	Value value;
	if (!context.TryGetCurrentSetting(Identifier(name), value) || value.IsNull()) {
		return fallback;
	}
	return value.GetValue<bool>();
}

Json ValueToJson(const Value &value) {
	if (value.IsNull()) {
		return Json::Null();
	}
	// JSON is a VARCHAR alias. Embed the parsed value so a JSON argument is not quoted again.
	if (value.type().IsJSONType()) {
		auto text = StringValue::Get(value);
		try {
			return Json::Parse(text);
		} catch (const std::exception &) {
			return Json::String(text);
		}
	}
	switch (value.type().id()) {
	case LogicalTypeId::BOOLEAN:
		return Json::Bool(value.GetValue<bool>());
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
		return Json::Number(value.GetValue<double>());
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY: {
		Json array = Json::Array();
		for (auto &child : ListValue::GetChildren(value)) {
			array.arr.push_back(ValueToJson(child));
		}
		return array;
	}
	case LogicalTypeId::STRUCT: {
		Json object = Json::Object();
		auto &children = StructValue::GetChildren(value);
		auto &types = StructType::GetChildTypes(value.type());
		for (idx_t i = 0; i < children.size() && i < types.size(); i++) {
			object.Set(types[i].first.GetIdentifierName(), ValueToJson(children[i]));
		}
		return object;
	}
	case LogicalTypeId::MAP: {
		Json object = Json::Object();
		auto &entries = ListValue::GetChildren(value);
		for (auto &entry : entries) {
			auto &pair = StructValue::GetChildren(entry);
			if (pair.size() == 2 && !pair[0].IsNull()) {
				object.Set(pair[0].ToString(), ValueToJson(pair[1]));
			}
		}
		return object;
	}
	default:
		return Json::String(value.ToString());
	}
}

Json ArgsToJson(const Value &value) {
	if (value.IsNull()) {
		return Json::Object();
	}
	if (value.type().id() == LogicalTypeId::VARCHAR) {
		auto text = Trim(StringValue::Get(value));
		if (text.empty()) {
			return Json::Object();
		}
		try {
			return Json::Parse(text);
		} catch (const std::exception &) {
			throw InvalidInputException("rvbbit.mcp: arguments must be JSON");
		}
	}
	auto json = ValueToJson(value);
	if (!json.IsObject() && !json.IsArray()) {
		throw InvalidInputException("rvbbit.mcp: arguments must be a JSON object or struct");
	}
	return json;
}

string Scrub(string text, const string &token) {
	if (token.size() >= 4) {
		for (size_t at = 0; (at = text.find(token, at)) != string::npos;) {
			text.replace(at, token.size(), "[redacted]");
			at += string("[redacted]").size();
		}
	}
	for (size_t at = 0; (at = text.find("sk-", at)) != string::npos;) {
		size_t end = at + 3;
		while (end < text.size()) {
			unsigned char ch = static_cast<unsigned char>(text[end]);
			if (!std::isalnum(ch) && ch != '-' && ch != '_') {
				break;
			}
			end++;
		}
		text.replace(at, end - at, "[redacted]");
		at += string("[redacted]").size();
	}
	return text;
}

bool MatchTool(const string &pattern, const string &tool) {
	if (pattern == "*") {
		return true;
	}
	if (!pattern.empty() && pattern.back() == '*') {
		auto prefix = pattern.substr(0, pattern.size() - 1);
		return tool.rfind(prefix, 0) == 0;
	}
	return pattern == tool;
}

bool ListHas(const Json &mode_object, const string &server, const string &tool, bool &server_listed) {
	server_listed = false;
	const Json *list = mode_object.Find(server);
	if (!list) {
		list = mode_object.Find("*");
	} else {
		server_listed = true;
	}
	if (!list) {
		auto star = mode_object.Find("*");
		if (!star) {
			return false;
		}
		list = star;
	} else if (!server_listed) {
		server_listed = mode_object.Find("*") != nullptr;
	}
	if (!list->IsArray()) {
		return false;
	}
	for (auto &item : list->arr) {
		if (item.IsString() && MatchTool(item.str, tool)) {
			return true;
		}
	}
	return false;
}

bool PolicyAllows(ClientContext &context, const string &server, const string &tool, bool mutate) {
	auto text = SettingText(context, "rvbbit_mcp_policy");
	if (text.empty()) {
		return true;
	}
	if (text.front() != '{') {
		std::ifstream in(text);
		if (!in) {
			throw InvalidInputException("rvbbit: cannot read rvbbit_mcp_policy file");
		}
		text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
	}
	Json policy;
	try {
		policy = Json::Parse(text);
	} catch (const std::exception &) {
		throw InvalidInputException("rvbbit: rvbbit_mcp_policy is not JSON");
	}
	string mode = mutate ? "mutate" : "read";
	if (auto deny = policy.Find("deny")) {
		if (auto denied = deny->Find(mode)) {
			bool listed = false;
			if (ListHas(*denied, server, tool, listed)) {
				return false;
			}
		}
	}
	string fallback = "allow";
	if (auto value = policy.Find("default"); value && value->IsString()) {
		fallback = Lower(value->str);
	}
	auto allow = policy.Find(mode);
	bool server_listed = false;
	bool matched = allow && allow->IsObject() && ListHas(*allow, server, tool, server_listed);
	if (fallback == "deny") {
		return matched;
	}
	if (allow && allow->IsObject() && (allow->Find(server) || allow->Find("*"))) {
		return matched;
	}
	return true;
}

vector<string> AllowedCommands(ClientContext &context) {
	auto text = SettingText(context, "rvbbit_mcp_allowed_commands");
	vector<string> commands;
	if (text.empty()) {
		return commands;
	}
	if (text.front() == '[') {
		auto parsed = Json::Parse(text);
		if (!parsed.IsArray()) {
			throw InvalidInputException("rvbbit_mcp_allowed_commands JSON must be an array of paths");
		}
		for (auto &item : parsed.arr) {
			if (item.IsString() && !Trim(item.str).empty()) {
				commands.push_back(Trim(item.str));
			}
		}
		return commands;
	}
	string current;
	for (auto ch : text) {
		if (ch == ',' || ch == '\n') {
			auto path = Trim(current);
			if (!path.empty()) {
				commands.push_back(path);
			}
			current.clear();
		} else {
			current.push_back(ch);
		}
	}
	auto path = Trim(current);
	if (!path.empty()) {
		commands.push_back(path);
	}
	return commands;
}

void RequireCommand(ClientContext &context, const string &command) {
	if (command.empty() || command.front() != '/') {
		throw InvalidInputException("rvbbit: stdio COMMAND must be an absolute path");
	}
	for (auto &allowed : AllowedCommands(context)) {
		if (allowed == command) {
			return;
		}
	}
	throw InvalidInputException("rvbbit: stdio command '" + command +
	                            "' is not in rvbbit_mcp_allowed_commands");
}

struct ToolInfo {
	string name;
	string description;
	string input_schema;
	bool read_only = false;
	bool hint_set = false;
	bool destructive = false;
	bool idempotent = false;
};

struct ResourceInfo {
	string uri;
	string name;
	string description;
	string mime;
};

struct CallLog {
	int64_t seq = 0;
	string server;
	string tool;
	string mode;
	bool is_error = false;
	string transport_error;
	int64_t latency_ms = 0;
	string idempotency_key;
	bool cache_hit = false;
	int64_t recorded_at = 0;
};

struct Server {
	string name;
	string secret_name;
	string transport;
	string url;
	string token;
	string command;
	vector<string> args;
	vector<std::pair<string, string>> env;
	vector<std::pair<string, string>> headers;
	vector<string> read_tools;
	vector<string> mutate_tools;
	int32_t concurrency = 4;
	string protocol;
	string session_id;
	string server_info;
	bool connected = false;
	vector<ToolInfo> tools;
	vector<ResourceInfo> resources;
	std::mutex mu;
#if !defined(__EMSCRIPTEN__)
	std::thread sse_thread;
	std::mutex sse_mu;
	std::condition_variable sse_cv;
	vector<string> sse_messages;
	string sse_post;
	std::atomic<bool> sse_stop {false};
	CURL *sse_easy = nullptr;
#endif
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
	pid_t pid = -1;
	int in_fd = -1;
	int out_fd = -1;
#endif
	unordered_map<string, string> read_cache;

	~Server();
};

struct McpState {
	std::mutex mu;
	unordered_map<string, shared_ptr<Server>> servers;
	vector<CallLog> calls;
	int64_t seq = 0;
	std::atomic<int64_t> rpc_id {1};
	idx_t mutation_query = 0;
	int32_t mutation_count = 0;
	ClientContext *mutation_context = nullptr;
};

McpState &State() {
	static McpState state;
	return state;
}

int64_t NowMicros() {
	return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch())
	    .count();
}

void Remember(ClientContext &context, CallLog row, const string &endpoint, const string &token, int status,
              const string &tool) {
	row.recorded_at = NowMicros();
	{
		auto &state = State();
		std::lock_guard<std::mutex> lock(state.mu);
		row.seq = ++state.seq;
		state.calls.push_back(row);
		if (state.calls.size() > 10000) {
			state.calls.erase(state.calls.begin());
		}
	}
	Json body = Json::Object();
	body.Set("model", Json::String(tool));
	body.Set("tool", Json::String(tool));
	if (row.cache_hit) {
		RecordCacheHit(context, "mcp", tool, row.server, endpoint);
		return;
	}
	RecordExchange(context, "mcp", endpoint, status, Scrub(body.Dump(), token), "", row.latency_ms, row.server,
	               endpoint, token);
}

#if !defined(__EMSCRIPTEN__)

void EnsureCurl() {
	static std::once_flag once;
	std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

// A loopback MCP server must not follow HTTP_PROXY. Remote URLs keep the process proxy.
void MaybeNoProxy(CURL *easy, const string &url) {
	auto scheme = url.find("://");
	auto start = scheme == string::npos ? 0 : scheme + 3;
	auto host = url.substr(start);
	if (host.rfind("127.0.0.1", 0) == 0 || host.rfind("localhost", 0) == 0 || host.rfind("[::1]", 0) == 0) {
		curl_easy_setopt(easy, CURLOPT_NOPROXY, "*");
	}
}

size_t WriteToString(char *ptr, size_t size, size_t nmemb, void *userdata) {
	auto *out = static_cast<string *>(userdata);
	out->append(ptr, size * nmemb);
	return size * nmemb;
}

size_t CaptureHeader(char *ptr, size_t size, size_t nmemb, void *userdata) {
	auto *headers = static_cast<vector<std::pair<string, string>> *>(userdata);
	string line(ptr, size * nmemb);
	auto colon = line.find(':');
	if (colon != string::npos) {
		auto key = Lower(Trim(line.substr(0, colon)));
		auto value = Trim(line.substr(colon + 1));
		headers->emplace_back(std::move(key), std::move(value));
	}
	return size * nmemb;
}

struct HttpReply {
	int status = 0;
	string body;
	vector<std::pair<string, string>> headers;
	string error;
};

HttpReply HttpPost(ClientContext &context, const string &url, const string &payload, const vector<string> &headers,
                   int timeout_sec) {
	HttpReply reply;
	EnsureCurl();
	CURL *easy = curl_easy_init();
	if (!easy) {
		reply.error = "could not start an HTTP transfer";
		return reply;
	}
	curl_slist *list = nullptr;
	for (auto &header : headers) {
		list = curl_slist_append(list, header.c_str());
	}
	char errbuf[CURL_ERROR_SIZE] {};
	curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
	curl_easy_setopt(easy, CURLOPT_POST, 1L);
	curl_easy_setopt(easy, CURLOPT_POSTFIELDS, payload.data());
	// long is 32-bit on Windows. The large size option stays correct for a big tool payload.
	curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
	curl_easy_setopt(easy, CURLOPT_HTTPHEADER, list);
	curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, WriteToString);
	curl_easy_setopt(easy, CURLOPT_WRITEDATA, &reply.body);
	curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, CaptureHeader);
	curl_easy_setopt(easy, CURLOPT_HEADERDATA, &reply.headers);
	curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, errbuf);
	curl_easy_setopt(easy, CURLOPT_TIMEOUT, static_cast<long>(timeout_sec));
	curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 10L);
	// Ignored on Windows, where libcurl does not use signals. Required on POSIX so a timeout
	// cannot use the process-wide SIGALRM handler.
	curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt(easy, CURLOPT_USERAGENT, "rvbbitduck");
	MaybeNoProxy(easy, url);
	auto verify = SettingBool(context, "rvbbit_tls_verify", true);
	curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, verify ? 1L : 0L);
	curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, verify ? 2L : 0L);
	auto code = curl_easy_perform(easy);
	long status = 0;
	curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
	reply.status = static_cast<int>(status);
	if (code != CURLE_OK) {
		reply.error = errbuf[0] ? errbuf : curl_easy_strerror(code);
	}
	curl_slist_free_all(list);
	curl_easy_cleanup(easy);
	return reply;
}

string HeaderValue(const vector<std::pair<string, string>> &headers, const string &name) {
	for (auto &header : headers) {
		if (header.first == name) {
			return header.second;
		}
	}
	return "";
}

Json ParseRpcBody(const string &body, const string &id) {
	auto trimmed = Trim(body);
	if (!trimmed.empty() && trimmed.front() == '{') {
		return Json::Parse(trimmed);
	}
	string data;
	string current;
	for (size_t i = 0; i <= body.size(); i++) {
		if (i == body.size() || body[i] == '\n') {
			auto line = Trim(current);
			current.clear();
			if (line.rfind("data:", 0) == 0) {
				auto piece = Trim(line.substr(5));
				if (piece != "[DONE]") {
					data += piece;
				}
			}
		} else {
			current.push_back(body[i]);
		}
	}
	if (Trim(data).empty()) {
		throw std::runtime_error("empty MCP response");
	}
	(void)id;
	return Json::Parse(data);
}

#if !defined(_WIN32)
void SpawnChild(Server &server) {
	if (server.pid > 0) {
		int status = 0;
		if (waitpid(server.pid, &status, WNOHANG) == 0) {
			return;
		}
		server.pid = -1;
	}
	if (server.in_fd >= 0) {
		close(server.in_fd);
		server.in_fd = -1;
	}
	if (server.out_fd >= 0) {
		close(server.out_fd);
		server.out_fd = -1;
	}
	vector<string> storage;
	storage.push_back(server.command);
	storage.insert(storage.end(), server.args.begin(), server.args.end());
	vector<char *> argv;
	for (auto &arg : storage) {
		argv.push_back(arg.data());
	}
	argv.push_back(nullptr);
	vector<string> env_storage;
	for (auto &item : server.env) {
		env_storage.push_back(item.first + "=" + item.second);
	}
	vector<char *> envp;
	for (auto &item : env_storage) {
		envp.push_back(item.data());
	}
	envp.push_back(nullptr);
	pid_t pid = -1;
	int to_child = -1;
	int from_child = -1;
	auto rc = rvbbit_spawn_pipes(server.command.c_str(), argv.data(), envp.data(), &pid, &to_child, &from_child);
	if (rc != 0) {
		throw InvalidInputException("rvbbit: could not spawn '" + server.command + "': " + strerror(rc));
	}
	server.pid = pid;
	server.in_fd = to_child;
	server.out_fd = from_child;
	server.connected = false;
	server.session_id.clear();
	server.tools.clear();
	server.resources.clear();
	server.read_cache.clear();
}

void StopChild(Server &server) {
	if (server.in_fd >= 0) {
		close(server.in_fd);
		server.in_fd = -1;
	}
	if (server.out_fd >= 0) {
		close(server.out_fd);
		server.out_fd = -1;
	}
	if (server.pid > 0) {
		kill(server.pid, SIGTERM);
		int status = 0;
		for (int i = 0; i < 10; i++) {
			if (waitpid(server.pid, &status, WNOHANG) == server.pid) {
				server.pid = -1;
				return;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		kill(server.pid, SIGKILL);
		waitpid(server.pid, &status, 0);
		server.pid = -1;
	}
}

bool ChildAlive(Server &server) {
	if (server.pid <= 0) {
		return false;
	}
	int status = 0;
	auto waited = waitpid(server.pid, &status, WNOHANG);
	if (waited == 0) {
		return true;
	}
	server.pid = -1;
	return false;
}

string ReadLine(Server &server, int timeout_sec, ClientContext &context) {
	string line;
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
	while (std::chrono::steady_clock::now() < deadline) {
		if (context.IsInterrupted()) {
			throw InterruptException();
		}
		pollfd fd {};
		fd.fd = server.out_fd;
		fd.events = POLLIN;
		auto rc = poll(&fd, 1, 100);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			throw InvalidInputException("rvbbit: stdio MCP server read failed");
		}
		if (rc == 0) {
			if (!ChildAlive(server)) {
				throw InvalidInputException("rvbbit: stdio MCP server exited");
			}
			continue;
		}
		char byte = 0;
		auto n = read(server.out_fd, &byte, 1);
		if (n == 0) {
			throw InvalidInputException("rvbbit: stdio MCP server exited");
		}
		if (n < 0) {
			throw InvalidInputException("rvbbit: stdio MCP server read failed");
		}
		if (byte == '\n') {
			return line;
		}
		line.push_back(byte);
	}
	throw InvalidInputException("rvbbit: stdio MCP server timed out");
}

void WriteLine(Server &server, const string &payload) {
	string line = payload + "\n";
	size_t sent = 0;
	while (sent < line.size()) {
		auto n = write(server.in_fd, line.data() + sent, line.size() - sent);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			throw InvalidInputException("rvbbit: stdio MCP server write failed");
		}
		sent += static_cast<size_t>(n);
	}
}
#endif

size_t SseWrite(char *ptr, size_t size, size_t nmemb, void *userdata) {
	auto *server = static_cast<Server *>(userdata);
	string chunk(ptr, size * nmemb);
	std::lock_guard<std::mutex> lock(server->sse_mu);
	static thread_local string pending;
	pending += chunk;
	size_t start = 0;
	while (true) {
		auto end = pending.find("\n\n", start);
		if (end == string::npos) {
			pending = pending.substr(start);
			break;
		}
		auto block = pending.substr(start, end - start);
		start = end + 2;
		string event;
		string data;
		string line;
		for (size_t i = 0; i <= block.size(); i++) {
			if (i == block.size() || block[i] == '\n') {
				if (line.rfind("event:", 0) == 0) {
					event = Trim(line.substr(6));
				} else if (line.rfind("data:", 0) == 0) {
					if (!data.empty()) {
						data.push_back('\n');
					}
					data += Trim(line.substr(5));
				}
				line.clear();
			} else {
				line.push_back(block[i]);
			}
		}
		if (event == "endpoint" && !data.empty()) {
			server->sse_post = data;
		} else if (!data.empty()) {
			server->sse_messages.push_back(data);
		}
		server->sse_cv.notify_all();
	}
	return size * nmemb;
}

void StopSse(Server &server) {
	server.sse_stop = true;
	if (server.sse_thread.joinable()) {
		server.sse_thread.join();
	}
	server.sse_stop = false;
	server.sse_post.clear();
	server.sse_messages.clear();
}

Server::~Server() {
	StopSse(*this);
#if !defined(_WIN32)
	StopChild(*this);
#endif
}

void StartSse(Server &server, ClientContext &context) {
	StopSse(server);
	EnsureCurl();
	server.sse_stop = false;
	auto url = server.url;
	auto verify = SettingBool(context, "rvbbit_tls_verify", true);
	server.sse_thread = std::thread([server_ptr = &server, url, verify] {
		try {
			CURL *easy = curl_easy_init();
			if (!easy) {
				return;
			}
			server_ptr->sse_easy = easy;
			curl_slist *list = nullptr;
			list = curl_slist_append(list, "Accept: text/event-stream");
			if (!server_ptr->token.empty()) {
				list = curl_slist_append(list, ("Authorization: Bearer " + server_ptr->token).c_str());
			}
			curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
			curl_easy_setopt(easy, CURLOPT_HTTPHEADER, list);
			curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, SseWrite);
			curl_easy_setopt(easy, CURLOPT_WRITEDATA, server_ptr);
			curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
			// Same as HttpPost: a no-op on Windows, and the POSIX way to avoid SIGALRM.
			curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
			MaybeNoProxy(easy, url);
			curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, verify ? 1L : 0L);
			curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, verify ? 2L : 0L);
			curl_easy_setopt(easy, CURLOPT_TIMEOUT, 0L);
			CURLM *multi = curl_multi_init();
			curl_multi_add_handle(multi, easy);
			while (!server_ptr->sse_stop) {
				int running = 0;
				curl_multi_perform(multi, &running);
				if (running == 0) {
					break;
				}
				curl_multi_poll(multi, nullptr, 0, 200, nullptr);
			}
			curl_multi_remove_handle(multi, easy);
			curl_multi_cleanup(multi);
			curl_slist_free_all(list);
			curl_easy_cleanup(easy);
			server_ptr->sse_easy = nullptr;
		} catch (...) {
		}
	});
	std::unique_lock<std::mutex> lock(server.sse_mu);
	if (!server.sse_cv.wait_for(lock, std::chrono::seconds(5), [&] { return !server.sse_post.empty() || server.sse_stop.load(); })) {
		lock.unlock();
		StopSse(server);
		throw InvalidInputException("rvbbit: legacy SSE server did not send an endpoint event");
	}
	if (server.sse_post.empty()) {
		throw InvalidInputException("rvbbit: legacy SSE server did not send an endpoint event");
	}
}

#if !defined(_WIN32)
Json StdioExchange(Server &server, ClientContext &context, const string &payload, const string &id, bool wait,
                   int timeout_sec) {
	if (!ChildAlive(server)) {
		SpawnChild(server);
		server.connected = false;
	}
	WriteLine(server, payload);
	if (!wait) {
		return Json::Object();
	}
	while (true) {
		auto line = ReadLine(server, timeout_sec, context);
		if (Trim(line).empty()) {
			continue;
		}
		auto message = Json::Parse(line);
		auto got = message.Find("id");
		if (!got) {
			continue;
		}
		if (got->IsString() && got->str == id) {
			return message;
		}
		if (got->IsNumber() && std::to_string(static_cast<int64_t>(got->num)) == id) {
			return message;
		}
	}
}
#endif

Json HttpExchange(Server &server, ClientContext &context, const string &payload, bool wait, int timeout_sec) {
	vector<string> headers;
	headers.push_back("Content-Type: application/json");
	headers.push_back("Accept: application/json, text/event-stream");
	if (!server.protocol.empty()) {
		headers.push_back("MCP-Protocol-Version: " + server.protocol);
	} else {
		headers.push_back(string("MCP-Protocol-Version: ") + MCP_PROTOCOL);
	}
	if (!server.session_id.empty()) {
		headers.push_back("Mcp-Session-Id: " + server.session_id);
	}
	if (!server.token.empty()) {
		headers.push_back("Authorization: Bearer " + server.token);
	}
	// Keep libcurl from waiting on 100-continue before a small JSON body.
	headers.push_back("Expect:");
	for (auto &header : server.headers) {
		headers.push_back(header.first + ": " + header.second);
	}
	auto url = server.transport == "sse" ? server.sse_post : server.url;
	auto reply = HttpPost(context, url, payload, headers, timeout_sec);
	if (!reply.error.empty() && reply.status == 0) {
		throw InvalidInputException("rvbbit: MCP HTTP failed: " + Scrub(reply.error, server.token));
	}
	auto session = HeaderValue(reply.headers, "mcp-session-id");
	if (!session.empty()) {
		server.session_id = session;
	}
	if (server.transport == "sse") {
		if (!wait) {
			return Json::Object();
		}
		if (reply.status >= 400) {
			throw InvalidInputException("rvbbit: MCP HTTP status " + std::to_string(reply.status));
		}
		std::unique_lock<std::mutex> lock(server.sse_mu);
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
		while (server.sse_messages.empty()) {
			if (server.sse_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
				throw InvalidInputException("rvbbit: legacy SSE response timed out");
			}
		}
		auto data = server.sse_messages.front();
		server.sse_messages.erase(server.sse_messages.begin());
		return Json::Parse(data);
	}
	if (!wait || reply.status == 202 || Trim(reply.body).empty()) {
		return Json::Object();
	}
	if (reply.status < 200 || reply.status >= 300) {
		throw InvalidInputException("rvbbit: MCP HTTP status " + std::to_string(reply.status));
	}
	return ParseRpcBody(reply.body, "");
}

#endif

#if defined(__EMSCRIPTEN__)
Server::~Server() {
}
#endif

string NextId() {
	return std::to_string(State().rpc_id.fetch_add(1));
}

Json RpcMessage(const string &id, const string &method, Json params, bool notification) {
	Json message = Json::Object();
	message.Set("jsonrpc", Json::String("2.0"));
	if (!notification) {
		message.Set("id", Json::String(id));
	}
	message.Set("method", Json::String(method));
	if (!params.IsNull()) {
		message.Set("params", std::move(params));
	}
	return message;
}

Json Exchange(Server &server, ClientContext &context, const string &method, Json params, bool notification) {
#if defined(__EMSCRIPTEN__)
	(void)server;
	(void)context;
	(void)method;
	(void)params;
	(void)notification;
	RefuseWasm();
	return Json::Object();
#else
	auto id = NextId();
	auto payload = RpcMessage(id, method, std::move(params), notification).Dump();
	int timeout = SettingInt(context, "rvbbit_timeout_sec", 60);
	if (timeout < 1) {
		timeout = 1;
	}
	Json message = Json::Object();
	if (server.transport == "stdio") {
#if defined(_WIN32)
		RefuseStdioPlatform();
#else
		message = StdioExchange(server, context, payload, id, !notification, timeout);
#endif
	} else {
		message = HttpExchange(server, context, payload, !notification, timeout);
	}
	if (notification) {
		return Json::Object();
	}
	if (auto error = message.Find("error")) {
		string detail = error->Dump();
		if (auto msg = error->Find("message"); msg && msg->IsString()) {
			detail = msg->str;
		}
		throw InvalidInputException("rvbbit: MCP " + method + " failed: " + Scrub(detail, server.token));
	}
	auto result = message.Find("result");
	if (!result) {
		throw InvalidInputException("rvbbit: MCP " + method + " returned no result");
	}
	return *result;
#endif
}

void LoadTools(Server &server, const Json &listed) {
	server.tools.clear();
	auto tools = listed.Find("tools");
	if (!tools || !tools->IsArray()) {
		return;
	}
	for (auto &tool : tools->arr) {
		ToolInfo info;
		if (auto name = tool.Find("name"); name && name->IsString()) {
			info.name = name->str;
		}
		if (auto description = tool.Find("description"); description && description->IsString()) {
			info.description = description->str;
		}
		if (auto schema = tool.Find("inputSchema")) {
			info.input_schema = schema->DumpInOrder();
		}
		if (auto annotations = tool.Find("annotations")) {
			if (auto hint = annotations->Find("readOnlyHint"); hint && hint->IsBool()) {
				info.read_only = hint->b;
				info.hint_set = true;
			}
			if (auto hint = annotations->Find("destructiveHint"); hint && hint->IsBool()) {
				info.destructive = hint->b;
			}
			if (auto hint = annotations->Find("idempotentHint"); hint && hint->IsBool()) {
				info.idempotent = hint->b;
			}
		}
		server.tools.push_back(std::move(info));
	}
}

void LoadResources(Server &server, const Json &listed) {
	server.resources.clear();
	auto resources = listed.Find("resources");
	if (!resources || !resources->IsArray()) {
		return;
	}
	for (auto &resource : resources->arr) {
		ResourceInfo info;
		if (auto uri = resource.Find("uri"); uri && uri->IsString()) {
			info.uri = uri->str;
		}
		if (auto name = resource.Find("name"); name && name->IsString()) {
			info.name = name->str;
		}
		if (auto description = resource.Find("description"); description && description->IsString()) {
			info.description = description->str;
		}
		if (auto mime = resource.Find("mimeType"); mime && mime->IsString()) {
			info.mime = mime->str;
		}
		server.resources.push_back(std::move(info));
	}
}

vector<string> ParseToolPatterns(const Value &value) {
	vector<string> patterns;
	if (value.IsNull()) {
		return patterns;
	}
	auto add = [&](string text) {
		text = Trim(text);
		if (!text.empty()) {
			patterns.push_back(std::move(text));
		}
	};
	if (value.type().id() == LogicalTypeId::LIST) {
		for (auto &child : ListValue::GetChildren(value)) {
			if (!child.IsNull()) {
				add(child.ToString());
			}
		}
		return patterns;
	}
	auto text = Trim(value.ToString());
	if (text.empty()) {
		return patterns;
	}
	if (text.front() == '[') {
		try {
			auto parsed = Json::Parse(text);
			if (parsed.IsArray()) {
				for (auto &item : parsed.arr) {
					if (item.IsString()) {
						add(item.str);
					}
				}
				return patterns;
			}
		} catch (const std::exception &) {
		}
		if (text.size() >= 2 && text.back() == ']') {
			text = text.substr(1, text.size() - 2);
		}
	}
	string current;
	for (auto ch : text) {
		if (ch == ',') {
			add(current);
			current.clear();
		} else {
			current.push_back(ch);
		}
	}
	add(current);
	return patterns;
}

bool PatternHit(const vector<string> &patterns, const string &tool) {
	for (auto &pattern : patterns) {
		if (MatchTool(pattern, tool)) {
			return true;
		}
	}
	return false;
}

vector<string> SessionReadPatterns(ClientContext &context, const string &server) {
	auto text = SettingText(context, "rvbbit_mcp_read_tools");
	if (text.empty()) {
		return {};
	}
	Json parsed;
	try {
		parsed = Json::Parse(text);
	} catch (const std::exception &) {
		throw InvalidInputException("rvbbit: rvbbit_mcp_read_tools must be a JSON object of server name to tool globs");
	}
	if (!parsed.IsObject()) {
		throw InvalidInputException("rvbbit: rvbbit_mcp_read_tools must be a JSON object of server name to tool globs");
	}
	const Json *list = parsed.Find(server);
	if (!list) {
		list = parsed.Find("*");
	}
	vector<string> patterns;
	if (!list || !list->IsArray()) {
		return patterns;
	}
	for (auto &item : list->arr) {
		if (item.IsString()) {
			auto pattern = Trim(item.str);
			if (!pattern.empty()) {
				patterns.push_back(pattern);
			}
		}
	}
	return patterns;
}

struct ToolMode {
	bool read = false;
	string source = "default";
};

//! Session read globs win, then the secret's MUTATE_TOOLS, then READ_TOOLS, then the
//! server hint. A tool with no hint and no override is a mutation.
ToolMode ClassifyTool(ClientContext &context, const Server &server, const ToolInfo *info, const string &tool) {
	if (PatternHit(SessionReadPatterns(context, server.name), tool)) {
		return {true, "setting"};
	}
	if (PatternHit(server.mutate_tools, tool)) {
		return {false, "secret"};
	}
	if (PatternHit(server.read_tools, tool)) {
		return {true, "secret"};
	}
	if (info && info->hint_set) {
		return {info->read_only, "hint"};
	}
	return {false, "default"};
}

string SecretText(const KeyValueSecret &secret, const char *key) {
	auto value = secret.TryGetValue(Identifier(key), false);
	if (value.IsNull()) {
		return "";
	}
	return Trim(value.ToString());
}

void ReadSecret(ClientContext &context, Server &server, const string &secret_name) {
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto entry = SecretManager::Get(context).GetSecretByName(transaction, secret_name);
	if (!entry || !entry->secret) {
		throw InvalidInputException("rvbbit: no MCP secret named '" + secret_name + "'");
	}
	if (entry->secret->GetType() != "rvbbit_mcp") {
		throw InvalidInputException("rvbbit: secret '" + secret_name + "' is not a rvbbit_mcp secret");
	}
	auto &secret = entry->secret->Cast<KeyValueSecret>();
	server.secret_name = secret_name;
	server.transport = Lower(SecretText(secret, "transport"));
	server.url = SecretText(secret, "url");
	server.token = SecretText(secret, "token");
	if (server.token.empty()) {
		server.token = SecretText(secret, "key");
	}
	server.command = SecretText(secret, "command");
	server.args.clear();
	auto args = secret.TryGetValue(Identifier("args"), false);
	if (!args.IsNull()) {
		if (args.type().id() == LogicalTypeId::LIST) {
			for (auto &child : ListValue::GetChildren(args)) {
				if (!child.IsNull()) {
					server.args.push_back(child.ToString());
				}
			}
		} else {
			auto parsed = Json::Parse(args.ToString());
			if (!parsed.IsArray()) {
				throw InvalidInputException("rvbbit: MCP ARGS must be a list or a JSON array");
			}
			for (auto &item : parsed.arr) {
				if (item.IsString()) {
					server.args.push_back(item.str);
				}
			}
		}
	}
	server.env.clear();
	auto env = SecretText(secret, "env");
	if (!env.empty()) {
		auto parsed = Json::Parse(env);
		if (!parsed.IsObject()) {
			throw InvalidInputException("rvbbit: MCP ENV must be a JSON object");
		}
		for (auto &entry_pair : parsed.obj) {
			server.env.emplace_back(entry_pair.first, entry_pair.second.IsString() ? entry_pair.second.str
			                                                                        : entry_pair.second.Dump());
		}
	}
	server.read_tools = ParseToolPatterns(secret.TryGetValue(Identifier("read_tools"), false));
	server.mutate_tools = ParseToolPatterns(secret.TryGetValue(Identifier("mutate_tools"), false));
	server.headers.clear();
	auto headers = SecretText(secret, "headers");
	if (!headers.empty()) {
		auto parsed = Json::Parse(headers);
		if (!parsed.IsObject()) {
			throw InvalidInputException("rvbbit: MCP HEADERS must be a JSON object");
		}
		for (auto &entry_pair : parsed.obj) {
			server.headers.emplace_back(entry_pair.first, entry_pair.second.IsString() ? entry_pair.second.str
			                                                                            : entry_pair.second.Dump());
		}
	}
	if (server.transport != "http" && server.transport != "sse" && server.transport != "stdio") {
		throw InvalidInputException("rvbbit: MCP TRANSPORT must be http, sse, or stdio");
	}
	server.concurrency = std::max(1, SettingInt(context, "rvbbit_mcp_server_concurrency", 4));
	if (server.transport == "stdio") {
		server.concurrency = 1;
	}
}

void Connect(Server &server, ClientContext &context) {
	RefuseExternal(context);
	if (server.transport == "stdio") {
#if defined(_WIN32) || defined(__EMSCRIPTEN__)
		RefuseStdioPlatform();
#else
		RequireCommand(context, server.command);
		if (!ChildAlive(server)) {
			SpawnChild(server);
		}
#endif
	} else if (server.url.empty()) {
		throw InvalidInputException("rvbbit: MCP HTTP secret needs URL");
	} else if (server.transport == "sse") {
#if defined(__EMSCRIPTEN__)
		RefuseWasm();
#else
		StartSse(server, context);
#endif
	}
	Json params = Json::Object();
	params.Set("protocolVersion", Json::String(MCP_PROTOCOL));
	params.Set("capabilities", Json::Object());
	Json client = Json::Object();
	client.Set("name", Json::String("rvbbitduck"));
	client.Set("version", Json::String(EXTENSION_VERSION));
	params.Set("clientInfo", std::move(client));
	auto result = Exchange(server, context, "initialize", std::move(params), false);
	auto version = result.Find("protocolVersion");
	if (!version || !version->IsString()) {
		throw InvalidInputException("rvbbit: MCP server did not return a protocol version");
	}
	if (version->str != "2024-11-05" && version->str != "2025-03-26" && version->str != "2025-06-18") {
		throw InvalidInputException("rvbbit: MCP protocol '" + version->str + "' is not supported");
	}
	server.protocol = version->str;
	if (auto info = result.Find("serverInfo")) {
		server.server_info = info->Dump();
	}
	Exchange(server, context, "notifications/initialized", Json::Object(), true);
	LoadTools(server, Exchange(server, context, "tools/list", Json::Object(), false));
	try {
		LoadResources(server, Exchange(server, context, "resources/list", Json::Object(), false));
	} catch (const InvalidInputException &) {
		server.resources.clear();
	}
	server.connected = true;
	server.read_cache.clear();
}

shared_ptr<Server> RequireServer(const string &name) {
	auto &state = State();
	std::lock_guard<std::mutex> lock(state.mu);
	auto found = state.servers.find(name);
	if (found == state.servers.end()) {
		throw InvalidInputException("rvbbit: MCP server '" + name + "' is not attached");
	}
	return found->second;
}

void EnsureConnected(Server &server, ClientContext &context) {
	std::lock_guard<std::mutex> lock(server.mu);
	if (!server.connected) {
		Connect(server, context);
	}
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
	if (server.transport == "stdio" && !ChildAlive(server)) {
		SpawnChild(server);
		Connect(server, context);
	}
#endif
}

const ToolInfo *FindTool(Server &server, const string &name) {
	for (auto &tool : server.tools) {
		if (tool.name == name) {
			return &tool;
		}
	}
	return nullptr;
}

string PublicEndpoint(const Server &server) {
	if (server.transport == "stdio") {
		return "stdio:" + server.command;
	}
	auto url = server.url;
	auto scheme = url.find("://");
	if (scheme != string::npos) {
		auto auth = scheme + 3;
		auto at = url.find('@', auth);
		auto slash = url.find('/', auth);
		if (at != string::npos && (slash == string::npos || at < slash)) {
			url.erase(auth, at + 1 - auth);
		}
	}
	return Scrub(url, server.token);
}

string HostOf(const Server &server) {
	if (server.transport == "stdio") {
		return "stdio";
	}
	auto url = server.url;
	auto scheme = url.find("://");
	auto start = scheme == string::npos ? 0 : scheme + 3;
	auto slash = url.find('/', start);
	auto host = slash == string::npos ? url.substr(start) : url.substr(start, slash - start);
	auto at = host.find('@');
	if (at != string::npos) {
		host = host.substr(at + 1);
	}
	return host;
}

Json CallToolRpc(Server &server, ClientContext &context, const string &tool, const Json &args,
                 const string &idempotency, bool read_only) {
	Json params = Json::Object();
	params.Set("name", Json::String(tool));
	params.Set("arguments", args);
	if (!idempotency.empty()) {
		Json meta = Json::Object();
		meta.Set("idempotencyKey", Json::String(idempotency));
		params.Set("_meta", std::move(meta));
	}
	auto attempts = read_only ? 3 : 1;
	InvalidInputException last("rvbbit: MCP call failed");
	for (int attempt = 1; attempt <= attempts; attempt++) {
		try {
			return Exchange(server, context, "tools/call", params, false);
		} catch (const InvalidInputException &ex) {
			last = ex;
			if (!read_only || attempt == attempts) {
				throw;
			}
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
			if (server.transport == "stdio" && !ChildAlive(server)) {
				SpawnChild(server);
				Connect(server, context);
			}
#endif
		}
	}
	throw last;
}

struct CallOutcome {
	string json;
	bool is_error = false;
	bool cache_hit = false;
	int64_t latency_ms = 0;
};

CallOutcome Invoke(ClientContext &context, const string &server_name, const string &tool, const Value &args_value,
                   const string &idempotency) {
	RefuseExternal(context);
	auto server = RequireServer(server_name);
	EnsureConnected(*server, context);
	ToolMode mode;
	{
		std::lock_guard<std::mutex> lock(server->mu);
		mode = ClassifyTool(context, *server, FindTool(*server, tool), tool);
	}
	bool read_only = mode.read;
	if (!PolicyAllows(context, server_name, tool, !read_only)) {
		throw InvalidInputException("rvbbit: MCP policy denies " + string(read_only ? "read" : "mutate") + " " +
		                            server_name + "." + tool);
	}
	if (!read_only) {
		if (!SettingBool(context, "rvbbit_mcp_allow_in_txn", false) && context.transaction.HasActiveTransaction() &&
		    !context.transaction.IsAutoCommit()) {
			throw InvalidInputException(
			    "rvbbit: MCP mutations are refused inside an explicit transaction. Commit first, or set "
			    "rvbbit_mcp_allow_in_txn.");
		}
		auto cap = SettingInt(context, "rvbbit_mcp_max_mutations", 100);
		auto &state = State();
		std::lock_guard<std::mutex> lock(state.mu);
		auto query = context.transaction.GetActiveQuery();
		if (state.mutation_context != &context || state.mutation_query != query) {
			state.mutation_context = &context;
			state.mutation_query = query;
			state.mutation_count = 0;
		}
		state.mutation_count++;
		if (cap >= 0 && state.mutation_count > cap) {
			throw InvalidInputException("rvbbit: MCP mutation cap (" + std::to_string(cap) +
			                            ") reached for this query");
		}
	}
	auto args = ArgsToJson(args_value);
	auto cache_key = tool + "\n" + args.Dump() + "\n" + idempotency;
	if (read_only) {
		std::lock_guard<std::mutex> lock(server->mu);
		auto found = server->read_cache.find(cache_key);
		if (found != server->read_cache.end()) {
			CallOutcome outcome;
			outcome.json = found->second;
			outcome.cache_hit = true;
			auto parsed = Json::Parse(found->second);
			if (auto flag = parsed.Find("isError"); flag && flag->IsBool()) {
				outcome.is_error = flag->b;
			}
			CallLog log;
			log.server = server_name;
			log.tool = tool;
			log.mode = "read";
			log.is_error = outcome.is_error;
			log.idempotency_key = idempotency;
			log.cache_hit = true;
			Remember(context, log, HostOf(*server), server->token, 200, tool);
			return outcome;
		}
	}
	auto started = std::chrono::steady_clock::now();
	Json result;
	try {
		std::lock_guard<std::mutex> lock(server->mu);
		AcquireProviderGate(context, "mcp:" + server_name, server->concurrency);
		struct Ticket {
			string gate;
			~Ticket() {
				ReleaseProviderGate(gate);
			}
		} ticket {"mcp:" + server_name};
		result = CallToolRpc(*server, context, tool, args, idempotency, read_only);
	} catch (const std::exception &ex) {
		CallLog log;
		log.server = server_name;
		log.tool = tool;
		log.mode = read_only ? "read" : "mutate";
		log.transport_error = Scrub(ex.what(), server->token);
		log.idempotency_key = idempotency;
		log.latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
		                     .count();
		Remember(context, log, HostOf(*server), server->token, 0, tool);
		throw InvalidInputException(log.transport_error);
	}
	Json wrapped = Json::Object();
	if (auto content = result.Find("content")) {
		wrapped.Set("content", *content);
	} else {
		wrapped.Set("content", Json::Array());
	}
	bool is_error = false;
	if (auto flag = result.Find("isError"); flag && flag->IsBool()) {
		is_error = flag->b;
	}
	wrapped.Set("isError", Json::Bool(is_error));
	if (auto structured = result.Find("structuredContent")) {
		wrapped.Set("structuredContent", *structured);
	}
	CallOutcome outcome;
	outcome.json = wrapped.Dump();
	outcome.is_error = is_error;
	outcome.latency_ms =
	    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
	if (read_only && !is_error) {
		std::lock_guard<std::mutex> lock(server->mu);
		server->read_cache[cache_key] = outcome.json;
	}
	CallLog log;
	log.server = server_name;
	log.tool = tool;
	log.mode = read_only ? "read" : "mutate";
	log.is_error = is_error;
	log.latency_ms = outcome.latency_ms;
	log.idempotency_key = idempotency;
	Remember(context, log, HostOf(*server), server->token, 200, tool);
	return outcome;
}

void Attach(ClientContext &context, const string &name, const string &secret_name) {
	RefuseExternal(context);
	if (Trim(name).empty()) {
		throw InvalidInputException("rvbbit: MCP server name must not be empty");
	}
	auto server = make_shared_ptr<Server>();
	server->name = name;
	ReadSecret(context, *server, secret_name);
	Connect(*server, context);
	{
		auto &state = State();
		std::lock_guard<std::mutex> lock(state.mu);
		auto previous = state.servers.find(name);
		if (previous != state.servers.end()) {
#if !defined(__EMSCRIPTEN__)
			std::lock_guard<std::mutex> server_lock(previous->second->mu);
			StopSse(*previous->second);
#if !defined(_WIN32)
			StopChild(*previous->second);
#endif
#endif
		}
		state.servers[name] = server;
	}
	McpSaveAttachment(context, name, secret_name);
}

void Detach(ClientContext &context, const string &name) {
	shared_ptr<Server> server;
	{
		auto &state = State();
		std::lock_guard<std::mutex> lock(state.mu);
		auto found = state.servers.find(name);
		if (found == state.servers.end()) {
			throw InvalidInputException("rvbbit: MCP server '" + name + "' is not attached");
		}
		server = found->second;
		state.servers.erase(found);
	}
#if !defined(__EMSCRIPTEN__)
	std::lock_guard<std::mutex> lock(server->mu);
	StopSse(*server);
#if !defined(_WIN32)
	StopChild(*server);
#endif
#endif
	McpDropAttachment(context, name);
}

void LoadPersisted(ClientContext &context) {
	auto rows = McpLoadAttachments(context);
	auto &state = State();
	std::lock_guard<std::mutex> lock(state.mu);
	for (auto &row : rows) {
		if (state.servers.find(row.first) != state.servers.end()) {
			continue;
		}
		auto server = make_shared_ptr<Server>();
		server->name = row.first;
		server->secret_name = row.second;
		state.servers[row.first] = server;
	}
}

string TextOf(const string &json) {
	auto parsed = Json::Parse(json);
	auto content = parsed.Find("content");
	string text;
	if (content && content->IsArray()) {
		for (auto &part : content->arr) {
			if (auto kind = part.Find("type"); kind && kind->IsString() && kind->str == "text") {
				if (auto value = part.Find("text"); value && value->IsString()) {
					if (!text.empty()) {
						text.push_back('\n');
					}
					text += value->str;
				}
			}
		}
	}
	return text;
}

string Cell(const Json &value) {
	if (value.IsNull()) {
		return "";
	}
	if (value.IsString()) {
		return value.str;
	}
	if (value.IsBool()) {
		return value.b ? "true" : "false";
	}
	return value.Dump();
}

struct RowTable {
	vector<string> columns;
	vector<vector<string>> rows;
};

void AddColumn(vector<string> &columns, identifier_set_t &seen, const string &name) {
	if (seen.insert(Identifier(name)).second) {
		columns.push_back(name);
	}
}

RowTable FromObjects(const Json &array) {
	RowTable table;
	identifier_set_t seen;
	for (auto &item : array.arr) {
		if (!item.IsObject()) {
			continue;
		}
		for (auto &field : item.obj) {
			AddColumn(table.columns, seen, field.first);
		}
	}
	if (table.columns.empty()) {
		table.columns.push_back("value");
		for (auto &item : array.arr) {
			if (!item.IsObject()) {
				table.rows.push_back({Cell(item)});
			}
		}
		return table;
	}
	for (auto &item : array.arr) {
		if (!item.IsObject()) {
			continue;
		}
		vector<string> row;
		for (auto &column : table.columns) {
			auto field = item.Find(column);
			row.push_back(field ? Cell(*field) : "");
		}
		table.rows.push_back(std::move(row));
	}
	return table;
}

bool SoleArray(const Json &object, const Json *&out) {
	const Json *found = nullptr;
	int count = 0;
	for (auto &field : object.obj) {
		if (field.second.IsArray()) {
			found = &field.second;
			count++;
		}
	}
	if (count != 1) {
		return false;
	}
	out = found;
	return true;
}

bool AllObjects(const Json &array) {
	if (!array.IsArray() || array.arr.empty()) {
		return false;
	}
	for (auto &item : array.arr) {
		if (!item.IsObject()) {
			return false;
		}
	}
	return true;
}

RowTable FromContent(const Json *content) {
	RowTable table;
	if (content && content->IsArray()) {
		for (auto &part : content->arr) {
			auto text = part.Find("text");
			if (!text || !text->IsString()) {
				continue;
			}
			try {
				auto parsed = Json::Parse(text->str);
				if (AllObjects(parsed)) {
					return FromObjects(parsed);
				}
			} catch (const std::exception &) {
			}
		}
	}
	bool mime = false;
	bool uri = false;
	if (content && content->IsArray()) {
		for (auto &part : content->arr) {
			if (part.Find("mimeType") || part.Find("mime_type")) {
				mime = true;
			}
			if (part.Find("uri")) {
				uri = true;
			}
		}
	}
	table.columns = {"idx", "type", "text"};
	if (mime) {
		table.columns.push_back("mime_type");
	}
	if (uri) {
		table.columns.push_back("uri");
	}
	if (!content || !content->IsArray()) {
		return table;
	}
	int idx = 0;
	for (auto &part : content->arr) {
		vector<string> row;
		row.push_back(std::to_string(idx++));
		auto type = part.Find("type");
		row.push_back(type && type->IsString() ? type->str : "");
		auto text = part.Find("text");
		row.push_back(text && text->IsString() ? text->str : "");
		if (mime) {
			auto value = part.Find("mimeType");
			if (!value) {
				value = part.Find("mime_type");
			}
			row.push_back(value && value->IsString() ? value->str : "");
		}
		if (uri) {
			auto value = part.Find("uri");
			row.push_back(value && value->IsString() ? value->str : "");
		}
		table.rows.push_back(std::move(row));
	}
	return table;
}

//! Bind calls the tool once and freezes the columns from that response.
RowTable BuildRows(const Json &result) {
	if (auto structured = result.Find("structuredContent")) {
		if (structured->IsArray()) {
			return FromObjects(*structured);
		}
		if (structured->IsObject()) {
			const Json *array = nullptr;
			if (SoleArray(*structured, array)) {
				return FromObjects(*array);
			}
			bool any_array = false;
			for (auto &field : structured->obj) {
				if (field.second.IsArray()) {
					any_array = true;
					break;
				}
			}
			// Several arrays is not one table. Fall through to the content blocks.
			if (!any_array) {
				RowTable scalar;
				vector<string> row;
				for (auto &field : structured->obj) {
					scalar.columns.push_back(field.first);
					row.push_back(Cell(field.second));
				}
				if (!scalar.columns.empty()) {
					scalar.rows.push_back(std::move(row));
					return scalar;
				}
			}
		}
	}
	return FromContent(result.Find("content"));
}

struct RowsData : public TableFunctionData {
	vector<string> columns;
	vector<vector<string>> rows;
};

struct RowsState : public GlobalTableFunctionState {
	idx_t offset = 0;
};

void CallFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	unordered_map<string, idx_t> reads;
	vector<string> values(args.size());
	vector<char> live(args.size(), 0);
	for (idx_t row = 0; row < args.size(); row++) {
		if (args.data[0].GetValue(row).IsNull() || args.data[1].GetValue(row).IsNull()) {
			result.SetValue(row, Value(result.GetType()));
			continue;
		}
		auto server = StringValue::Get(args.data[0].GetValue(row));
		auto tool = StringValue::Get(args.data[1].GetValue(row));
		Value arguments = args.ColumnCount() > 2 ? args.data[2].GetValue(row) : Value(LogicalType::VARCHAR);
		string idempotency;
		if (args.ColumnCount() > 3 && !args.data[3].GetValue(row).IsNull()) {
			idempotency = StringValue::Get(args.data[3].GetValue(row));
		}
		auto key = server + "\n" + tool + "\n" + ArgsToJson(arguments).Dump() + "\n" + idempotency;
		auto server_ptr = RequireServer(server);
		bool read_only = false;
		{
			std::lock_guard<std::mutex> lock(server_ptr->mu);
			if (!server_ptr->connected) {
				Connect(*server_ptr, context);
			}
			read_only = ClassifyTool(context, *server_ptr, FindTool(*server_ptr, tool), tool).read;
		}
		if (read_only) {
			auto found = reads.find(key);
			if (found != reads.end()) {
				values[row] = values[found->second];
				live[row] = 1;
				continue;
			}
		}
		auto outcome = Invoke(context, server, tool, arguments, idempotency);
		values[row] = outcome.json;
		live[row] = 1;
		if (read_only) {
			reads[key] = row;
		}
	}
	for (idx_t row = 0; row < args.size(); row++) {
		if (!live[row]) {
			continue;
		}
		result.SetValue(row, Value(values[row]));
	}
}

void TextFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	CallFunction(args, state, result);
	for (idx_t row = 0; row < args.size(); row++) {
		auto value = result.GetValue(row);
		if (value.IsNull()) {
			continue;
		}
		result.SetValue(row, Value(TextOf(StringValue::Get(value))));
	}
}

void AttachFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	for (idx_t row = 0; row < args.size(); row++) {
		if (args.data[0].GetValue(row).IsNull() || args.data[1].GetValue(row).IsNull()) {
			result.SetValue(row, Value(result.GetType()));
			continue;
		}
		auto name = StringValue::Get(args.data[0].GetValue(row));
		auto secret = StringValue::Get(args.data[1].GetValue(row));
		Attach(context, name, secret);
		auto server = RequireServer(name);
		std::lock_guard<std::mutex> lock(server->mu);
		result.SetValue(row, Value("attached " + name + " (" + server->transport + ", " + server->protocol + ", " +
		                               std::to_string(server->tools.size()) + " tools)"));
	}
}

void DetachFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	for (idx_t row = 0; row < args.size(); row++) {
		if (args.data[0].GetValue(row).IsNull()) {
			result.SetValue(row, Value(result.GetType()));
			continue;
		}
		Detach(context, StringValue::Get(args.data[0].GetValue(row)));
		result.SetValue(row, Value::BOOLEAN(true));
	}
}

void ProbeFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	child_list_t<LogicalType> children;
	children.push_back({"server_name", LogicalType::VARCHAR});
	children.push_back({"protocol", LogicalType::VARCHAR});
	children.push_back({"latency_ms", LogicalType::BIGINT});
	children.push_back({"tool_count", LogicalType::BIGINT});
	children.push_back({"transport", LogicalType::VARCHAR});
	auto type = LogicalType::STRUCT(std::move(children));
	for (idx_t row = 0; row < args.size(); row++) {
		if (args.data[0].GetValue(row).IsNull()) {
			result.SetValue(row, Value(type));
			continue;
		}
		auto name = StringValue::Get(args.data[0].GetValue(row));
		auto server = RequireServer(name);
		auto started = std::chrono::steady_clock::now();
		EnsureConnected(*server, context);
		{
			std::lock_guard<std::mutex> lock(server->mu);
			LoadTools(*server, Exchange(*server, context, "tools/list", Json::Object(), false));
		}
		auto latency = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
		                   .count();
		std::lock_guard<std::mutex> lock(server->mu);
		string info_name = server->name;
		if (!server->server_info.empty()) {
			try {
				auto info = Json::Parse(server->server_info);
				if (auto value = info.Find("name"); value && value->IsString()) {
					info_name = value->str;
				}
			} catch (const std::exception &) {
			}
		}
		vector<Value> values {Value(info_name), Value(server->protocol), Value::BIGINT(latency),
		                      Value::BIGINT(static_cast<int64_t>(server->tools.size())), Value(server->transport)};
		result.SetValue(row, Value::STRUCT(type, std::move(values)));
	}
}

unique_ptr<FunctionData> ServersBind(ClientContext &context, TableFunctionBindInput &, vector<LogicalType> &types,
                                     vector<Identifier> &names) {
	LoadPersisted(context);
	names = {Identifier("name"),     Identifier("secret_name"), Identifier("transport"), Identifier("endpoint"),
	         Identifier("protocol"), Identifier("connected"),   Identifier("tool_count")};
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BIGINT};
	return make_uniq<RowsData>();
}

unique_ptr<GlobalTableFunctionState> ServersInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<RowsState>();
}

void ServersScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<RowsState>();
	if (state.offset > 0) {
		output.SetCardinalityUnsafe(0);
		return;
	}
	vector<shared_ptr<Server>> servers;
	{
		auto &mcp = State();
		std::lock_guard<std::mutex> lock(mcp.mu);
		for (auto &entry : mcp.servers) {
			servers.push_back(entry.second);
		}
	}
	idx_t count = 0;
	for (auto &server : servers) {
		if (count >= STANDARD_VECTOR_SIZE) {
			break;
		}
		std::lock_guard<std::mutex> lock(server->mu);
		output.data[0].SetValue(count, Value(server->name));
		output.data[1].SetValue(count, Value(server->secret_name));
		output.data[2].SetValue(count, Value(server->transport));
		output.data[3].SetValue(count, server->transport.empty() ? Value(LogicalType::VARCHAR) : Value(PublicEndpoint(*server)));
		output.data[4].SetValue(count, Value(server->protocol));
		output.data[5].SetValue(count, Value::BOOLEAN(server->connected));
		output.data[6].SetValue(count, Value::BIGINT(static_cast<int64_t>(server->tools.size())));
		count++;
	}
	state.offset = count;
	output.SetCardinalityUnsafe(count);
}

unique_ptr<FunctionData> ToolsBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                   vector<Identifier> &names) {
	names = {Identifier("name"),     Identifier("description"), Identifier("input_schema"), Identifier("read_only"),
	         Identifier("destructive"), Identifier("idempotent"), Identifier("mode"), Identifier("source")};
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN,
	         LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::VARCHAR};
	auto data = make_uniq<RowsData>();
	if (input.inputs.empty() || input.inputs[0].IsNull() || ExplainCostActive()) {
		return std::move(data);
	}
	auto server = RequireServer(StringValue::Get(input.inputs[0]));
	EnsureConnected(*server, context);
	std::lock_guard<std::mutex> lock(server->mu);
	data->columns = {"name"};
	for (auto &tool : server->tools) {
		auto mode = ClassifyTool(context, *server, &tool, tool.name);
		data->rows.push_back({tool.name, tool.description, tool.input_schema, mode.read ? "true" : "false",
		                      tool.destructive ? "true" : "false", tool.idempotent ? "true" : "false",
		                      mode.read ? "read" : "mutate", mode.source});
	}
	return std::move(data);
}

void ToolsScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &rows = input.bind_data->Cast<RowsData>();
	auto &state = input.global_state->Cast<RowsState>();
	idx_t count = 0;
	while (state.offset < rows.rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = rows.rows[state.offset++];
		output.data[0].SetValue(count, Value(row[0]));
		output.data[1].SetValue(count, Value(row[1]));
		output.data[2].SetValue(count, Value(row[2]));
		output.data[3].SetValue(count, Value::BOOLEAN(row[3] == "true"));
		output.data[4].SetValue(count, Value::BOOLEAN(row[4] == "true"));
		output.data[5].SetValue(count, Value::BOOLEAN(row[5] == "true"));
		output.data[6].SetValue(count, Value(row[6]));
		output.data[7].SetValue(count, Value(row[7]));
		count++;
	}
	output.SetCardinalityUnsafe(count);
}

unique_ptr<FunctionData> ResourcesBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                      vector<Identifier> &names) {
	names = {Identifier("uri"), Identifier("name"), Identifier("description"), Identifier("mime_type")};
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	auto data = make_uniq<RowsData>();
	if (input.inputs.empty() || input.inputs[0].IsNull() || ExplainCostActive()) {
		return std::move(data);
	}
	auto server = RequireServer(StringValue::Get(input.inputs[0]));
	EnsureConnected(*server, context);
	std::lock_guard<std::mutex> lock(server->mu);
	for (auto &resource : server->resources) {
		data->rows.push_back({resource.uri, resource.name, resource.description, resource.mime});
	}
	return std::move(data);
}

void ResourcesScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &rows = input.bind_data->Cast<RowsData>();
	auto &state = input.global_state->Cast<RowsState>();
	idx_t count = 0;
	while (state.offset < rows.rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = rows.rows[state.offset++];
		for (idx_t col = 0; col < row.size(); col++) {
			output.data[col].SetValue(count, Value(row[col]));
		}
		count++;
	}
	output.SetCardinalityUnsafe(count);
}

unique_ptr<FunctionData> CallsBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                   vector<Identifier> &names) {
	names = {Identifier("seq"),
	         Identifier("server"),
	         Identifier("tool"),
	         Identifier("mode"),
	         Identifier("is_error"),
	         Identifier("transport_error"),
	         Identifier("latency_ms"),
	         Identifier("idempotency_key"),
	         Identifier("cache_hit"),
	         Identifier("recorded_at")};
	types = {LogicalType::BIGINT,  LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::BOOLEAN, LogicalType::VARCHAR, LogicalType::BIGINT,  LogicalType::VARCHAR,
	         LogicalType::BOOLEAN, LogicalType::TIMESTAMP_TZ};
	auto data = make_uniq<RowsData>();
	auto &state = State();
	std::lock_guard<std::mutex> lock(state.mu);
	for (auto &call : state.calls) {
		data->rows.push_back({std::to_string(call.seq), call.server, call.tool, call.mode, call.is_error ? "true" : "false",
		                      call.transport_error, std::to_string(call.latency_ms), call.idempotency_key,
		                      call.cache_hit ? "true" : "false", std::to_string(call.recorded_at)});
	}
	return std::move(data);
}

void CallsScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &rows = input.bind_data->Cast<RowsData>();
	auto &state = input.global_state->Cast<RowsState>();
	idx_t count = 0;
	while (state.offset < rows.rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = rows.rows[state.offset++];
		output.data[0].SetValue(count, Value::BIGINT(std::stoll(row[0])));
		output.data[1].SetValue(count, Value(row[1]));
		output.data[2].SetValue(count, Value(row[2]));
		output.data[3].SetValue(count, Value(row[3]));
		output.data[4].SetValue(count, Value::BOOLEAN(row[4] == "true"));
		output.data[5].SetValue(count, Value(row[5]));
		output.data[6].SetValue(count, Value::BIGINT(std::stoll(row[6])));
		output.data[7].SetValue(count, Value(row[7]));
		output.data[8].SetValue(count, Value::BOOLEAN(row[8] == "true"));
		int64_t micros = std::stoll(row[9]);
		output.data[9].SetValue(count, micros == 0 ? Value(LogicalType::TIMESTAMP_TZ) : Value::TIMESTAMPTZ(timestamp_tz_t(micros)));
		count++;
	}
	output.SetCardinalityUnsafe(count);
}

unique_ptr<FunctionData> McpRowsBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                    vector<Identifier> &names) {
	auto data = make_uniq<RowsData>();
	if (input.inputs.size() < 2 || input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		names = {Identifier("value")};
		types = {LogicalType::VARCHAR};
		return std::move(data);
	}
	if (ExplainCostActive()) {
		names = {Identifier("value")};
		types = {LogicalType::VARCHAR};
		return std::move(data);
	}
	auto server_name = StringValue::Get(input.inputs[0]);
	auto tool = StringValue::Get(input.inputs[1]);
	Value args = input.inputs.size() > 2 ? input.inputs[2] : Value(LogicalType::VARCHAR);
	auto server = RequireServer(server_name);
	EnsureConnected(*server, context);
	ToolMode mode;
	{
		std::lock_guard<std::mutex> lock(server->mu);
		mode = ClassifyTool(context, *server, FindTool(*server, tool), tool);
	}
	if (!mode.read) {
		throw InvalidInputException(
		    "rvbbit.mcp_rows only unwraps read tools. Mark the tool readOnlyHint, or list it in READ_TOOLS or "
		    "rvbbit_mcp_read_tools. Use rvbbit.mcp_call for mutations.");
	}
	auto outcome = Invoke(context, server_name, tool, args, "");
	auto table = BuildRows(Json::Parse(outcome.json));
	for (auto &column : table.columns) {
		names.push_back(Identifier(column));
		types.push_back(LogicalType::VARCHAR);
	}
	data->columns = table.columns;
	data->rows = std::move(table.rows);
	return std::move(data);
}

ScalarFunction McpScalar(const string &name, scalar_function_t func, bool text) {
	(void)text;
	ScalarFunction fun(Identifier(name),
	                   {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY,
	                    LogicalType::VARCHAR},
	                   LogicalType::VARCHAR, func);
	fun.SetVolatile();
	fun.SetFallible();
	fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	// The idempotency key is optional. A default NULL keeps the three-argument call working.
	return fun;
}

string QuoteIdent(const string &name) {
	string out = "\"";
	for (auto ch : name) {
		if (ch == '"') {
			out += "\"\"";
		} else {
			out.push_back(ch);
		}
	}
	out.push_back('"');
	return out;
}

string QuoteLiteral(const string &name) {
	string out = "'";
	for (auto ch : name) {
		if (ch == '\'') {
			out += "''";
		} else {
			out.push_back(ch);
		}
	}
	out.push_back('\'');
	return out;
}

string DefaultWrapSchema(const string &server) {
	string out = "mcp_";
	for (unsigned char ch : server) {
		if (std::isalnum(ch)) {
			out.push_back(static_cast<char>(std::tolower(ch)));
		} else {
			out.push_back('_');
		}
	}
	return out;
}

string NamedBind(TableFunctionBindInput &input, const char *key) {
	auto found = input.named_parameters.find(Identifier(key));
	if (found == input.named_parameters.end() || found->second.IsNull()) {
		return "";
	}
	return StringValue::Get(found->second);
}

string PositionalBind(const vector<Value> &inputs, idx_t index) {
	if (index >= inputs.size() || inputs[index].IsNull()) {
		return "";
	}
	return StringValue::Get(inputs[index]);
}

void McpArgsFunction(DataChunk &args, ExpressionState &, Vector &result) {
	if (args.ColumnCount() % 2 != 0) {
		throw InvalidInputException("rvbbit.mcp_args expects key, value pairs");
	}
	for (idx_t row = 0; row < args.size(); row++) {
		auto object = Json::Object();
		for (idx_t col = 0; col < args.ColumnCount(); col += 2) {
			auto key = args.data[col].GetValue(row);
			if (key.IsNull() || key.type().id() != LogicalTypeId::VARCHAR) {
				throw InvalidInputException("rvbbit.mcp_args keys must be non-null strings");
			}
			auto value = args.data[col + 1].GetValue(row);
			if (value.IsNull()) {
				continue;
			}
			object.Set(StringValue::Get(key), ValueToJson(value));
		}
		result.SetValue(row, Value(object.Dump()));
	}
}

void McpIsErrorFunction(DataChunk &args, ExpressionState &, Vector &result) {
	for (idx_t row = 0; row < args.size(); row++) {
		auto value = args.data[0].GetValue(row);
		if (value.IsNull()) {
			result.SetValue(row, Value(LogicalType::BOOLEAN));
			continue;
		}
		try {
			auto parsed = Json::Parse(StringValue::Get(value));
			auto flag = parsed.Find("isError");
			result.SetValue(row, Value::BOOLEAN(flag && flag->IsBool() && flag->b));
		} catch (const std::exception &) {
			result.SetValue(row, Value(LogicalType::BOOLEAN));
		}
	}
}

string SqlTypeName(const Json &schema) {
	if (auto any = schema.Find("anyOf"); any && any->IsArray()) {
		for (auto &option : any->arr) {
			if (auto kind = option.Find("type"); kind && kind->IsString() && kind->str != "null") {
				return SqlTypeName(option);
			}
		}
	}
	string type;
	if (auto kind = schema.Find("type"); kind && kind->IsString()) {
		type = kind->str;
	} else if (auto kind = schema.Find("type"); kind && kind->IsArray()) {
		for (auto &option : kind->arr) {
			if (option.IsString() && option.str != "null") {
				type = option.str;
				break;
			}
		}
	}
	if (type == "integer") {
		return "BIGINT";
	}
	if (type == "number") {
		return "DOUBLE";
	}
	if (type == "boolean") {
		return "BOOLEAN";
	}
	if (type == "object") {
		return "JSON";
	}
	if (type == "array") {
		auto items = schema.Find("items");
		if (!items) {
			return "JSON";
		}
		auto item = SqlTypeName(*items);
		if (item == "VARCHAR" || item == "BIGINT" || item == "DOUBLE" || item == "BOOLEAN") {
			return item + "[]";
		}
		return "JSON";
	}
	return "VARCHAR";
}

struct MacroArg {
	string name;
	string sql_type;
	bool required = false;
};

vector<MacroArg> SchemaArgs(const string &input_schema) {
	vector<MacroArg> args;
	if (input_schema.empty()) {
		return args;
	}
	Json schema;
	try {
		schema = Json::Parse(input_schema);
	} catch (const std::exception &) {
		return args;
	}
	auto properties = schema.Find("properties");
	if (!properties || !properties->IsObject()) {
		return args;
	}
	identifier_set_t required;
	if (auto list = schema.Find("required"); list && list->IsArray()) {
		for (auto &item : list->arr) {
			if (item.IsString() && !item.str.empty()) {
				required.insert(Identifier(item.str));
			}
		}
	}
	for (auto &field : properties->obj) {
		if (field.first.empty()) {
			continue;
		}
		MacroArg arg;
		arg.name = field.first;
		arg.sql_type = SqlTypeName(field.second);
		arg.required = required.find(Identifier(field.first)) != required.end();
		args.push_back(std::move(arg));
	}
	std::stable_partition(args.begin(), args.end(), [](const MacroArg &arg) { return arg.required; });
	return args;
}

string SignatureText(const vector<MacroArg> &args) {
	string out;
	for (idx_t i = 0; i < args.size(); i++) {
		if (i) {
			out += ", ";
		}
		out += args[i].name + " " + args[i].sql_type;
		if (!args[i].required) {
			out += " := NULL";
		}
	}
	return out;
}

string ArgsCall(const vector<MacroArg> &args) {
	if (args.empty()) {
		return "'{}'";
	}
	string out = "rvbbit.mcp_args(";
	for (idx_t i = 0; i < args.size(); i++) {
		if (i) {
			out += ", ";
		}
		out += QuoteLiteral(args[i].name) + ", " + QuoteIdent(args[i].name);
	}
	out += ")";
	return out;
}

Identifier DefaultCatalog(ClientContext &context) {
	return DatabaseManager::GetDefaultDatabase(context);
}

void ExecSql(ClientContext &context, const string &sql) {
	// A SELECT that binds this function is a read-only transaction, so the catalog
	// change runs on its own connection and commits before the caller uses the macros.
	Connection connection(*context.db);
	auto result = connection.Query(sql);
	if (result->HasError()) {
		throw InvalidInputException(result->GetError());
	}
}

void EnsureSchema(ClientContext &context, const string &schema) {
	ExecSql(context, "CREATE SCHEMA IF NOT EXISTS " + QuoteIdent(schema));
}

void InstallMacro(ClientContext &context, const string &sql) {
	ExecSql(context, sql);
}

void DropMacro(ClientContext &context, const Identifier &, const string &schema, const string &name, CatalogType type) {
	string kind = type == CatalogType::TABLE_MACRO_ENTRY ? "MACRO TABLE" : "MACRO";
	ExecSql(context, "DROP " + kind + " IF EXISTS " + QuoteIdent(schema) + "." + QuoteIdent(name));
}

unique_ptr<FunctionData> WrapBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                  vector<Identifier> &names) {
	auto data = make_uniq<RowsData>();
	names = {Identifier("schema"), Identifier("name"), Identifier("kind"), Identifier("tool"), Identifier("mode"),
	         Identifier("arguments")};
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	if (input.inputs.empty() || input.inputs[0].IsNull()) {
		throw InvalidInputException("rvbbit.mcp_wrap needs a server name");
	}
	auto server_name = StringValue::Get(input.inputs[0]);
	auto glob = NamedBind(input, "tool_glob");
	if (glob.empty()) {
		glob = PositionalBind(input.inputs, 1);
	}
	auto schema = NamedBind(input, "schema");
	if (schema.empty()) {
		schema = PositionalBind(input.inputs, 2);
	}
	if (schema.empty()) {
		schema = DefaultWrapSchema(server_name);
	}
	if (ExplainCostActive()) {
		return std::move(data);
	}
	auto server = RequireServer(server_name);
	EnsureConnected(*server, context);
	struct Planned {
		ToolInfo tool;
		bool read;
		string mode;
	};
	vector<Planned> planned;
	{
		std::lock_guard<std::mutex> lock(server->mu);
		for (auto &tool : server->tools) {
			if (tool.name.empty()) {
				continue;
			}
			if (!glob.empty() && glob != "*" && !MatchTool(glob, tool.name)) {
				continue;
			}
			auto mode = ClassifyTool(context, *server, &tool, tool.name);
			planned.push_back({tool, mode.read, mode.read ? "read" : "mutate"});
		}
	}
	EnsureSchema(context, schema);
	bool needs_json = false;
	for (auto &item : planned) {
		for (auto &arg : SchemaArgs(item.tool.input_schema)) {
			if (arg.sql_type == "JSON" || arg.sql_type.find("JSON") != string::npos) {
				needs_json = true;
			}
		}
	}
	if (needs_json) {
		ExecSql(context, "LOAD json");
	}
	auto qualified = QuoteIdent(schema) + ".";
	auto call_of = [&](const string &function_name, const Planned &item, const vector<MacroArg> &args) {
		return function_name + "(" + QuoteLiteral(server_name) + ", " + QuoteLiteral(item.tool.name) + ", " +
		       ArgsCall(args) + ")";
	};
	for (auto &item : planned) {
		auto args = SchemaArgs(item.tool.input_schema);
		auto signature = SignatureText(args);
		auto macro_name = qualified + QuoteIdent(item.tool.name);
		string scalar;
		string table;
		if (item.read) {
			scalar = "CREATE OR REPLACE MACRO " + macro_name + "(" + signature + ") AS " +
			         call_of("rvbbit.mcp_text", item, args);
			table = "CREATE OR REPLACE MACRO " + macro_name + "(" + signature +
			        ") AS TABLE SELECT * FROM rvbbit.mcp_rows(" + QuoteLiteral(server_name) + ", " +
			        QuoteLiteral(item.tool.name) + ", " + ArgsCall(args) + ")";
		} else {
			auto call = call_of("rvbbit.mcp_call", item, args);
			// One mcp_call. The struct and the table both expose result and is_error, like CALL MCP.
			scalar = "CREATE OR REPLACE MACRO " + macro_name + "(" + signature + ") AS (SELECT {'result': result, "
			         "'is_error': rvbbit.mcp_is_error(result)} FROM (SELECT " + call + " AS result))";
			table = "CREATE OR REPLACE MACRO " + macro_name + "(" + signature + ") AS TABLE SELECT result, "
			        "rvbbit.mcp_is_error(result) AS is_error FROM (SELECT " + call + " AS result)";
		}
		InstallMacro(context, scalar);
		data->rows.push_back({schema, item.tool.name, "scalar", item.tool.name, item.mode, signature});
		InstallMacro(context, table);
		data->rows.push_back({schema, item.tool.name, "table", item.tool.name, item.mode, signature});
	}
	return std::move(data);
}

vector<vector<string>> DropWrappedMacros(ClientContext &context, const string &server_name, const string &schema_in) {
	auto schema = schema_in.empty() ? DefaultWrapSchema(server_name) : schema_in;
	vector<vector<string>> rows;
	auto catalog = DefaultCatalog(context);
	auto entry = Catalog::GetSchema(context, catalog, Identifier(schema), OnEntryNotFound::RETURN_NULL);
	if (!entry) {
		return rows;
	}
	vector<std::pair<string, CatalogType>> found;
	auto collect = [&](CatalogType type) {
		entry->Scan(context, type, [&](CatalogEntry &item) {
			found.push_back({item.name.GetIdentifierName(), type});
		});
	};
	collect(CatalogType::MACRO_ENTRY);
	collect(CatalogType::TABLE_MACRO_ENTRY);
	for (auto &item : found) {
		DropMacro(context, catalog, schema, item.first, item.second);
		rows.push_back({schema, item.first, item.second == CatalogType::TABLE_MACRO_ENTRY ? "table" : "scalar"});
	}
	return rows;
}

string UnwrapSchema(TableFunctionBindInput &input) {
	auto schema = NamedBind(input, "schema");
	if (schema.empty()) {
		schema = PositionalBind(input.inputs, 1);
	}
	return schema;
}

unique_ptr<FunctionData> UnwrapBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                    vector<Identifier> &names) {
	auto data = make_uniq<RowsData>();
	names = {Identifier("schema"), Identifier("name"), Identifier("kind")};
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	if (input.inputs.empty() || input.inputs[0].IsNull()) {
		throw InvalidInputException("rvbbit.mcp_unwrap needs a server name");
	}
	if (ExplainCostActive()) {
		return std::move(data);
	}
	auto rows = DropWrappedMacros(context, StringValue::Get(input.inputs[0]), UnwrapSchema(input));
	data->rows = std::move(rows);
	return std::move(data);
}

void UnwrapScalar(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	for (idx_t row = 0; row < args.size(); row++) {
		if (args.data[0].GetValue(row).IsNull()) {
			result.SetValue(row, Value(LogicalType::BIGINT));
			continue;
		}
		string schema;
		if (args.ColumnCount() > 1 && !args.data[1].GetValue(row).IsNull()) {
			schema = StringValue::Get(args.data[1].GetValue(row));
		}
		auto dropped = DropWrappedMacros(context, StringValue::Get(args.data[0].GetValue(row)), schema);
		result.SetValue(row, Value::BIGINT(static_cast<int64_t>(dropped.size())));
	}
}

} // namespace

bool ServerAttached(const string &server_name, shared_ptr<Server> &server) {
	auto &state = State();
	std::lock_guard<std::mutex> lock(state.mu);
	auto found = state.servers.find(server_name);
	if (found == state.servers.end()) {
		return false;
	}
	server = found->second;
	return true;
}

bool McpResolveTool(const string &server_name, const string &tool, string &resolved, string &error) {
	shared_ptr<Server> server;
	resolved = server_name;
	if (!ServerAttached(server_name, server)) {
		// The default wrap schema is mcp_<attach name>. Accept that name in FROM MCP / CALL MCP.
		const string prefix = "mcp_";
		if (server_name.rfind(prefix, 0) == 0) {
			auto suffix = server_name.substr(prefix.size());
			if (!suffix.empty() && DefaultWrapSchema(suffix) == server_name && ServerAttached(suffix, server)) {
				resolved = suffix;
			}
		}
	}
	if (!server) {
		error = "unknown MCP server '" + server_name +
		        "'. Attach it with rvbbit.mcp_attach. FROM MCP and CALL MCP use that attach name. "
		        "mcp_wrap puts macros in schema mcp_<name> unless you pass schema := '<attach name>'. "
		        "FROM MCP mcp_<name>.tool also reaches the attached server.";
		return false;
	}
	std::lock_guard<std::mutex> lock(server->mu);
	if (!FindTool(*server, tool)) {
		error = "unknown MCP tool '" + tool + "' on server '" + resolved + "'";
		return false;
	}
	return true;
}

bool SameWord(const string &text, const char *word) {
	return StringUtil::CIEquals(text, word);
}

ParserExtensionParseResult McpGrammarHint(ParserExtensionInfo *, const vector<SimpleToken> &tokens) {
	idx_t end = tokens.size();
	for (idx_t i = 0; i < tokens.size(); i++) {
		if (tokens[i].text == ";") {
			end = i;
			break;
		}
	}
	for (idx_t i = 1; i + 3 < end; i++) {
		if (!SameWord(tokens[i].text, "mcp")) {
			continue;
		}
		auto &prev = tokens[i - 1].text;
		if (!SameWord(prev, "from") && !SameWord(prev, "join") && !SameWord(prev, "call") &&
		    !SameWord(prev, "lateral") && prev != ",") {
			continue;
		}
		if (tokens[i + 2].text != ".") {
			continue;
		}
		ParserExtensionParseResult result(
		    "MCP grammar is off. Turn it on with SET active_grammar_extensions = ['rvbbit']");
		result.consumed_tokens = -1;
		return result;
	}
	ParserExtensionParseResult skip;
	skip.consumed_tokens = 0;
	return skip;
}

void RegisterMcpParserHint(DBConfig &config) {
	ParserExtension extension;
	extension.parse_function = McpGrammarHint;
	ParserExtension::Register(config, std::move(extension));
}

void McpRowsScanReal(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	ResourcesScan(context, input, output);
}

string StartMcpLoopback(ClientContext &context, const string &transport, const string &secret_name);

void LoopbackFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	for (idx_t row = 0; row < args.size(); row++) {
		if (args.ColumnCount() < 2 || args.data[0].GetValue(row).IsNull() || args.data[1].GetValue(row).IsNull()) {
			result.SetValue(row, Value(result.GetType()));
			continue;
		}
		auto transport = StringValue::Get(args.data[0].GetValue(row));
		auto secret_name = StringValue::Get(args.data[1].GetValue(row));
		result.SetValue(row, Value(StartMcpLoopback(context, transport, secret_name)));
	}
}

void RegisterMcpFunctions(ExtensionLoader &loader) {
	ScalarFunctionSet call_set(Identifier("mcp_call"));
	auto call = McpScalar("mcp_call", CallFunction, false);
	// Rebuild with a default on the last argument via FunctionParameter, which ScalarFunction's
	// vector constructor does not express. Register the parameter form instead.
	(void)call;
	ScalarFunction call_fun(
	    Identifier("mcp_call"),
	    {FunctionParameter("server", LogicalType::VARCHAR), FunctionParameter("tool", LogicalType::VARCHAR),
	     FunctionParameter("args", LogicalType::ANY, Value(LogicalType::VARCHAR)),
	     FunctionParameter("idempotency_key", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))},
	    LogicalType::VARCHAR, CallFunction);
	call_fun.SetVolatile();
	call_fun.SetFallible();
	call_fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(call_fun);
	ScalarFunction text_fun(
	    Identifier("mcp_text"),
	    {FunctionParameter("server", LogicalType::VARCHAR), FunctionParameter("tool", LogicalType::VARCHAR),
	     FunctionParameter("args", LogicalType::ANY, Value(LogicalType::VARCHAR)),
	     FunctionParameter("idempotency_key", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))},
	    LogicalType::VARCHAR, TextFunction);
	text_fun.SetVolatile();
	text_fun.SetFallible();
	text_fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(text_fun);
	ScalarFunction attach_fun(Identifier("mcp_attach"),
	                          {FunctionParameter("name", LogicalType::VARCHAR),
	                           FunctionParameter("secret", LogicalType::VARCHAR)},
	                          LogicalType::VARCHAR, AttachFunction);
	attach_fun.SetVolatile();
	attach_fun.SetFallible();
	attach_fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(attach_fun);
	ScalarFunction detach_fun(Identifier("mcp_detach"), {FunctionParameter("name", LogicalType::VARCHAR)},
	                          LogicalType::BOOLEAN, DetachFunction);
	detach_fun.SetVolatile();
	detach_fun.SetFallible();
	detach_fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(detach_fun);
	child_list_t<LogicalType> probe_children;
	probe_children.push_back({"server_name", LogicalType::VARCHAR});
	probe_children.push_back({"protocol", LogicalType::VARCHAR});
	probe_children.push_back({"latency_ms", LogicalType::BIGINT});
	probe_children.push_back({"tool_count", LogicalType::BIGINT});
	probe_children.push_back({"transport", LogicalType::VARCHAR});
	ScalarFunction probe_fun(Identifier("mcp_probe"), {FunctionParameter("name", LogicalType::VARCHAR)},
	                         LogicalType::STRUCT(std::move(probe_children)), ProbeFunction);
	probe_fun.SetVolatile();
	probe_fun.SetFallible();
	probe_fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(probe_fun);

	TableFunction servers(Identifier("mcp_servers"), {}, ServersScan, ServersBind, ServersInit);
	loader.RegisterFunction(servers);
	TableFunction tools(Identifier("mcp_tools"), {LogicalType::VARCHAR}, ToolsScan, ToolsBind, ServersInit);
	loader.RegisterFunction(tools);
	TableFunction resources(Identifier("mcp_resources"), {LogicalType::VARCHAR}, ResourcesScan, ResourcesBind, ServersInit);
	loader.RegisterFunction(resources);
	TableFunction calls(Identifier("mcp_calls"), {}, CallsScan, CallsBind, ServersInit);
	loader.RegisterFunction(calls);
	TableFunction rows(Identifier("mcp_rows"), {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY},
	                   McpRowsScanReal, McpRowsBind, ServersInit);
	loader.RegisterFunction(rows);
	FunctionSignature wrap_signature(
	    {FunctionParameter(Identifier("server"), LogicalType::VARCHAR),
	     FunctionParameter(Identifier("tool_glob"), LogicalType::VARCHAR, Value(LogicalType::VARCHAR)),
	     FunctionParameter(Identifier("schema"), LogicalType::VARCHAR, Value(LogicalType::VARCHAR))},
	    LogicalType::INVALID);
	TableFunction wrap(Identifier("mcp_wrap"), std::move(wrap_signature), ResourcesScan, WrapBind, ServersInit);
	loader.RegisterFunction(wrap);
	FunctionSignature unwrap_signature(
	    {FunctionParameter(Identifier("server"), LogicalType::VARCHAR),
	     FunctionParameter(Identifier("schema"), LogicalType::VARCHAR, Value(LogicalType::VARCHAR))},
	    LogicalType::INVALID);
	TableFunction unwrap(Identifier("mcp_unwrap"), std::move(unwrap_signature), ResourcesScan, UnwrapBind, ServersInit);
	loader.RegisterFunction(unwrap);
	ScalarFunction unwrap_scalar(
	    Identifier("mcp_unwrap"),
	    {FunctionParameter(Identifier("server"), LogicalType::VARCHAR),
	     FunctionParameter(Identifier("schema"), LogicalType::VARCHAR, Value(LogicalType::VARCHAR))},
	    LogicalType::BIGINT, UnwrapScalar);
	unwrap_scalar.SetVolatile();
	unwrap_scalar.SetFallible();
	unwrap_scalar.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(unwrap_scalar);
	ScalarFunction args_fun(Identifier("mcp_args"), vector<LogicalType> {}, LogicalType::VARCHAR, McpArgsFunction, nullptr,
	                        nullptr, nullptr, LogicalType::ANY, FunctionStability::CONSISTENT,
	                        FunctionNullHandling::SPECIAL_HANDLING);
	args_fun.SetFallible();
	loader.RegisterFunction(args_fun);
	ScalarFunction is_error_fun(Identifier("mcp_is_error"), {FunctionParameter("result", LogicalType::VARCHAR)},
	                            LogicalType::BOOLEAN, McpIsErrorFunction);
	is_error_fun.SetFallible();
	is_error_fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(is_error_fun);
	// Distinct from the other scalar callbacks. MSVC identical-code folding must not merge it.
	ScalarFunction loopback_fun(Identifier("mcp_loopback"),
	                            {FunctionParameter(Identifier("transport"), LogicalType::VARCHAR),
	                             FunctionParameter(Identifier("secret_name"), LogicalType::VARCHAR)},
	                            LogicalType::VARCHAR, LoopbackFunction);
	loopback_fun.SetVolatile();
	loopback_fun.SetFallible();
	loopback_fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(loopback_fun);
	RegisterMcpParserHint(DBConfig::GetConfig(loader.GetDatabaseInstance()));
	(void)call_set;
}

} // namespace rvbbit
} // namespace duckdb
