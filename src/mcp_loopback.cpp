#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "json_mini.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/enums/on_create_conflict.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace duckdb {
namespace rvbbit {

namespace {

// Fixed fixture token. It is not a credential. Callers check that it never
// reaches the ledger, http_log, or an error string. This file does not print it.
const char *LOOPBACK_TOKEN = "sk-mcp-secret";
const char *LOOPBACK_SESSION = "loop-session";

string LowerCopy(string value) {
	for (auto &ch : value) {
		if (ch >= 'A' && ch <= 'Z') {
			ch = static_cast<char>(ch - 'A' + 'a');
		}
	}
	return value;
}

string TrimCopy(string value) {
	while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r')) {
		value.erase(value.begin());
	}
	while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) {
		value.pop_back();
	}
	return value;
}

#if !defined(__EMSCRIPTEN__)

#if defined(_WIN32)
using sock_t = SOCKET;
const sock_t kInvalid = INVALID_SOCKET;
#else
using sock_t = int;
const sock_t kInvalid = -1;
#endif

void CloseSock(sock_t fd) {
	if (fd == kInvalid) {
		return;
	}
#if defined(_WIN32)
	closesocket(fd);
#else
	::close(fd);
#endif
}

struct SockGuard {
	sock_t fd = kInvalid;
	~SockGuard() {
		CloseSock(fd);
		fd = kInvalid;
	}
};

void InitSockets() {
#if defined(_WIN32)
	static std::once_flag once;
	std::call_once(once, [] {
		WSADATA data;
		if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
			throw InvalidInputException("rvbbit: could not start the MCP loopback server");
		}
	});
#else
	(void)0;
#endif
}

bool SendAll(sock_t fd, const char *data, size_t len) {
	size_t sent = 0;
	while (sent < len) {
		int flags = 0;
#if defined(MSG_NOSIGNAL)
		flags = MSG_NOSIGNAL;
#endif
		auto n = ::send(fd, data + sent, static_cast<int>(len - sent), flags);
		if (n <= 0) {
			return false;
		}
		sent += static_cast<size_t>(n);
	}
	return true;
}

bool SendAll(sock_t fd, const string &data) {
	return SendAll(fd, data.data(), data.size());
}

void Tune(sock_t fd) {
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));
#if defined(__APPLE__)
	setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
#if defined(_WIN32)
	DWORD ms = 5000;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&ms), sizeof(ms));
#else
	timeval tv {};
	tv.tv_sec = 5;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

struct HttpRequest {
	string method;
	string path;
	string body;
	string session;
};

bool ReadRequest(sock_t fd, HttpRequest &request) {
	string buffer;
	while (buffer.find("\r\n\r\n") == string::npos) {
		char tmp[2048];
		auto n = ::recv(fd, tmp, sizeof(tmp), 0);
		if (n <= 0) {
			return false;
		}
		buffer.append(tmp, static_cast<size_t>(n));
		if (buffer.size() > 65536) {
			return false;
		}
	}
	auto header_end = buffer.find("\r\n\r\n");
	auto headers = buffer.substr(0, header_end);
	auto rest = buffer.substr(header_end + 4);
	auto line_end = headers.find("\r\n");
	auto start_line = line_end == string::npos ? headers : headers.substr(0, line_end);
	auto first = start_line.find(' ');
	auto second = first == string::npos ? string::npos : start_line.find(' ', first + 1);
	if (first == string::npos) {
		return false;
	}
	request.method = start_line.substr(0, first);
	auto path = second == string::npos ? start_line.substr(first + 1) : start_line.substr(first + 1, second - first - 1);
	auto query = path.find('?');
	request.path = query == string::npos ? path : path.substr(0, query);
	size_t length = 0;
	size_t cursor = line_end == string::npos ? headers.size() : line_end + 2;
	while (cursor < headers.size()) {
		auto next = headers.find("\r\n", cursor);
		auto line = headers.substr(cursor, next == string::npos ? string::npos : next - cursor);
		cursor = next == string::npos ? headers.size() : next + 2;
		auto colon = line.find(':');
		if (colon == string::npos) {
			continue;
		}
		auto key = LowerCopy(TrimCopy(line.substr(0, colon)));
		auto value = TrimCopy(line.substr(colon + 1));
		// Never keep the bearer token. The loopback does not check it and must not echo it.
		if (key == "authorization") {
			continue;
		}
		if (key == "content-length") {
			try {
				length = static_cast<size_t>(std::stoul(value));
			} catch (const std::exception &) {
				return false;
			}
		} else if (key == "mcp-session-id") {
			request.session = value;
		}
	}
	if (length > 1024 * 1024) {
		return false;
	}
	while (rest.size() < length) {
		char tmp[2048];
		auto n = ::recv(fd, tmp, sizeof(tmp), 0);
		if (n <= 0) {
			return false;
		}
		rest.append(tmp, static_cast<size_t>(n));
	}
	request.body = rest.substr(0, length);
	return true;
}

bool WriteHttp(sock_t fd, int status, const string &reason, const string &type, const string &body, bool stream) {
	string head = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
	if (!type.empty()) {
		head += "Content-Type: " + type + "\r\n";
	}
	if (!stream) {
		head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
		head += "Connection: close\r\n";
	} else {
		head += "Cache-Control: no-cache\r\n";
		head += "Connection: keep-alive\r\n";
	}
	head += "Mcp-Session-Id: ";
	head += LOOPBACK_SESSION;
	head += "\r\n\r\n";
	if (!SendAll(fd, head)) {
		return false;
	}
	return body.empty() || SendAll(fd, body);
}

struct RpcReply {
	bool omit = false;
	Json body = Json::Object();
};

Json ToolEcho() {
	Json tool = Json::Object();
	tool.Set("name", Json::String("echo"));
	tool.Set("description", Json::String("Repeat a message"));
	Json schema = Json::Object();
	schema.Set("type", Json::String("object"));
	Json props = Json::Object();
	Json message = Json::Object();
	message.Set("type", Json::String("string"));
	props.Set("message", std::move(message));
	schema.Set("properties", std::move(props));
	Json required = Json::Array();
	required.arr.push_back(Json::String("message"));
	schema.Set("required", std::move(required));
	tool.Set("inputSchema", std::move(schema));
	Json annotations = Json::Object();
	annotations.Set("readOnlyHint", Json::Bool(true));
	annotations.Set("destructiveHint", Json::Bool(false));
	annotations.Set("idempotentHint", Json::Bool(true));
	tool.Set("annotations", std::move(annotations));
	return tool;
}

Json ToolWrite() {
	Json tool = Json::Object();
	tool.Set("name", Json::String("write_note"));
	tool.Set("description", Json::String("Store a note"));
	Json schema = Json::Object();
	schema.Set("type", Json::String("object"));
	Json props = Json::Object();
	Json text = Json::Object();
	text.Set("type", Json::String("string"));
	props.Set("text", std::move(text));
	schema.Set("properties", std::move(props));
	tool.Set("inputSchema", std::move(schema));
	Json annotations = Json::Object();
	annotations.Set("readOnlyHint", Json::Bool(false));
	annotations.Set("destructiveHint", Json::Bool(true));
	annotations.Set("idempotentHint", Json::Bool(false));
	tool.Set("annotations", std::move(annotations));
	return tool;
}

Json RpcError(const Json &id, const string &message) {
	Json body = Json::Object();
	body.Set("jsonrpc", Json::String("2.0"));
	body.Set("id", id);
	Json error = Json::Object();
	error.Set("code", Json::Number(-32000));
	error.Set("message", Json::String(message));
	body.Set("error", std::move(error));
	return body;
}

RpcReply HandleRpc(const string &raw, const string &session) {
	RpcReply reply;
	Json request;
	try {
		request = Json::Parse(raw.empty() ? "{}" : raw);
	} catch (const std::exception &) {
		reply.body = RpcError(Json::Null(), "malformed JSON");
		return reply;
	}
	Json id = Json::Null();
	if (auto found = request.Find("id")) {
		id = *found;
	}
	auto method_json = request.Find("method");
	string method = method_json && method_json->IsString() ? method_json->str : "";
	if (method != "initialize" && session != LOOPBACK_SESSION) {
		reply.body = RpcError(id, "missing session");
		return reply;
	}
	Json result = Json::Object();
	if (method == "initialize") {
		result.Set("protocolVersion", Json::String("2025-03-26"));
		Json capabilities = Json::Object();
		capabilities.Set("tools", Json::Object());
		capabilities.Set("resources", Json::Object());
		result.Set("capabilities", std::move(capabilities));
		Json info = Json::Object();
		info.Set("name", Json::String("loopback-mcp"));
		info.Set("version", Json::String("1"));
		result.Set("serverInfo", std::move(info));
	} else if (method == "notifications/initialized") {
		reply.omit = true;
		return reply;
	} else if (method == "tools/list") {
		Json tools = Json::Array();
		tools.arr.push_back(ToolEcho());
		tools.arr.push_back(ToolWrite());
		result.Set("tools", std::move(tools));
	} else if (method == "resources/list") {
		Json resources = Json::Array();
		Json note = Json::Object();
		note.Set("uri", Json::String("memo://note"));
		note.Set("name", Json::String("note"));
		note.Set("description", Json::String("a note"));
		note.Set("mimeType", Json::String("text/plain"));
		resources.arr.push_back(std::move(note));
		result.Set("resources", std::move(resources));
	} else if (method == "tools/call") {
		auto params = request.Find("params");
		string name;
		Json arguments = Json::Object();
		string idempotency;
		if (params) {
			if (auto found = params->Find("name"); found && found->IsString()) {
				name = found->str;
			}
			if (auto found = params->Find("arguments"); found && found->IsObject()) {
				arguments = *found;
			}
			if (auto meta = params->Find("_meta")) {
				if (auto key = meta->Find("idempotencyKey"); key && key->IsString()) {
					idempotency = key->str;
				}
			}
		}
		string text;
		Json structured = Json::Array();
		if (name == "echo") {
			if (auto message = arguments.Find("message"); message && message->IsString()) {
				text = message->str;
			}
			if (!idempotency.empty()) {
				text += "|" + idempotency;
			}
			Json row = Json::Object();
			row.Set("message", Json::String(text));
			structured.arr.push_back(std::move(row));
		} else if (name == "write_note") {
			text = "wrote ";
			if (auto note = arguments.Find("text"); note && note->IsString()) {
				text += note->str;
			}
			if (!idempotency.empty()) {
				text += "|" + idempotency;
			}
		} else {
			reply.body = RpcError(id, "unknown tool");
			return reply;
		}
		Json content = Json::Array();
		Json part = Json::Object();
		part.Set("type", Json::String("text"));
		part.Set("text", Json::String(text));
		content.arr.push_back(std::move(part));
		result.Set("content", std::move(content));
		result.Set("isError", Json::Bool(false));
		if (name == "echo") {
			result.Set("structuredContent", std::move(structured));
		}
	} else {
		reply.body = RpcError(id, "unknown method");
		return reply;
	}
	reply.body = Json::Object();
	reply.body.Set("jsonrpc", Json::String("2.0"));
	reply.body.Set("id", std::move(id));
	reply.body.Set("result", std::move(result));
	return reply;
}

struct Loopback {
	sock_t listen_fd = kInvalid;
	int port = 0;
	string message_url;
	std::mutex mu;
	std::condition_variable cv;
	vector<string> messages;
	std::thread accept_thread;

	~Loopback() = default;
};

void ServeSse(Loopback *self, sock_t fd) {
	if (!WriteHttp(fd, 200, "OK", "text/event-stream", "", true)) {
		return;
	}
	if (!SendAll(fd, "event: endpoint\ndata: " + self->message_url + "\n\n")) {
		return;
	}
	while (true) {
		string message;
		{
			std::unique_lock<std::mutex> lock(self->mu);
			self->cv.wait_for(lock, std::chrono::milliseconds(200), [&] { return !self->messages.empty(); });
			if (self->messages.empty()) {
				lock.unlock();
				if (!SendAll(fd, ": ping\n\n")) {
					return;
				}
				continue;
			}
			message = std::move(self->messages.front());
			self->messages.erase(self->messages.begin());
		}
		if (!SendAll(fd, "event: message\ndata: " + message + "\n\n")) {
			return;
		}
	}
}

void HandleClient(Loopback *self, sock_t fd) {
	SockGuard guard;
	guard.fd = fd;
	Tune(fd);
	HttpRequest request;
	if (!ReadRequest(fd, request)) {
		return;
	}
	if (request.method == "GET" && request.path == "/sse") {
		ServeSse(self, fd);
		return;
	}
	if (request.method != "POST" || (request.path != "/" && request.path != "/message")) {
		WriteHttp(fd, 404, "Not Found", "application/json", "{\"error\":\"not found\"}", false);
		return;
	}
	auto reply = HandleRpc(request.body, request.session);
	if (request.path == "/message") {
		if (!reply.omit) {
			std::lock_guard<std::mutex> lock(self->mu);
			self->messages.push_back(reply.body.Dump());
			self->cv.notify_all();
		}
		WriteHttp(fd, 202, "Accepted", "", "", false);
		return;
	}
	if (reply.omit) {
		WriteHttp(fd, 202, "Accepted", "", "", false);
		return;
	}
	WriteHttp(fd, 200, "OK", "application/json", reply.body.Dump(), false);
}

void AcceptLoop(Loopback *self) {
	while (true) {
		auto client = ::accept(self->listen_fd, nullptr, nullptr);
		if (client == kInvalid) {
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			continue;
		}
		std::thread([self, client] {
			try {
				HandleClient(self, client);
			} catch (...) {
			}
		}).detach();
	}
}

Loopback *StartListener() {
	InitSockets();
	auto fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (fd == kInvalid) {
		throw InvalidInputException("rvbbit: could not start the MCP loopback server");
	}
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&one), sizeof(one));
	sockaddr_in addr {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
		CloseSock(fd);
		throw InvalidInputException("rvbbit: could not bind the MCP loopback server");
	}
	if (::listen(fd, 16) != 0) {
		CloseSock(fd);
		throw InvalidInputException("rvbbit: could not listen on the MCP loopback server");
	}
	sockaddr_in bound {};
#if defined(_WIN32)
	int bound_len = sizeof(bound);
#else
	socklen_t bound_len = sizeof(bound);
#endif
	if (::getsockname(fd, reinterpret_cast<sockaddr *>(&bound), &bound_len) != 0) {
		CloseSock(fd);
		throw InvalidInputException("rvbbit: could not read the MCP loopback port");
	}
	auto *server = new Loopback();
	server->listen_fd = fd;
	server->port = ntohs(bound.sin_port);
	server->message_url = "http://127.0.0.1:" + std::to_string(server->port) + "/message";
	server->accept_thread = std::thread([server] {
		try {
			AcceptLoop(server);
		} catch (...) {
		}
	});
	server->accept_thread.detach();
	return server;
}

void InstallSecret(ClientContext &context, const string &secret_name, const string &transport, const string &url) {
	CreateSecretInput input;
	input.type = Identifier("rvbbit_mcp");
	input.provider = Identifier("config");
	input.name = Identifier(secret_name);
	input.persist_type = SecretPersistType::TEMPORARY;
	input.on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
	input.options["transport"] = Value(transport);
	input.options["url"] = Value(url);
	input.options["token"] = Value(LOOPBACK_TOKEN);
	SecretManager::Get(context).CreateSecret(context, input);
}

#endif

} // namespace

string StartMcpLoopback(ClientContext &context, const string &transport_in, const string &secret_name_in) {
#if defined(__EMSCRIPTEN__)
	(void)context;
	(void)transport_in;
	(void)secret_name_in;
	throw InvalidInputException("rvbbit MCP is not available in this WASM build");
#else
	auto transport = LowerCopy(TrimCopy(transport_in));
	auto secret_name = TrimCopy(secret_name_in);
	if (transport != "http" && transport != "sse") {
		throw InvalidInputException("rvbbit.mcp_loopback transport must be http or sse");
	}
	if (secret_name.empty()) {
		throw InvalidInputException("rvbbit.mcp_loopback needs a secret name");
	}
	auto *server = StartListener();
	string url = transport == "sse" ? "http://127.0.0.1:" + std::to_string(server->port) + "/sse"
	                                 : "http://127.0.0.1:" + std::to_string(server->port) + "/";
	InstallSecret(context, secret_name, transport, url);
	return url;
#endif
}

} // namespace rvbbit
} // namespace duckdb
