#include "engine.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

#include <cctype>

namespace duckdb {
namespace rvbbit {

namespace {

string TrimCopy(string value) {
	while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
		value.erase(value.begin());
	}
	while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
		value.pop_back();
	}
	return value;
}

string LowerCopy(string value) {
	for (auto &ch : value) {
		ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	}
	return value;
}

string TrimSlash(string url) {
	while (!url.empty() && url.back() == '/') {
		url.pop_back();
	}
	return url;
}

bool IsProviderName(const string &name) {
	if (name.empty() || name.size() > 64) {
		return false;
	}
	auto first = static_cast<unsigned char>(name[0]);
	if (!std::isalpha(first) && name[0] != '_') {
		return false;
	}
	for (auto ch : name) {
		auto c = static_cast<unsigned char>(ch);
		if (!std::isalnum(c) && ch != '_') {
			return false;
		}
	}
	return true;
}

//! Raw address: scheme://[userinfo@]host[:port]/model-id
//! The model id is the path without its leading slash. Slashes inside the id stay.
//! userinfo is the API key (the password, when userinfo is user:password).
//! Query strings and fragments are rejected so a key there cannot be logged.
struct RawAddress {
	string base_url;
	string host;
	string api_key;
	string model_id;
};

RawAddress ParseRawAddress(const string &text) {
	auto lower = LowerCopy(text);
	string scheme;
	size_t rest_at = 0;
	if (lower.rfind("https://", 0) == 0) {
		scheme = "https";
		rest_at = 8;
	} else if (lower.rfind("http://", 0) == 0) {
		scheme = "http";
		rest_at = 7;
	} else {
		throw InvalidInputException("rvbbit: a raw model address must start with http:// or https://");
	}
	auto rest = text.substr(rest_at);
	if (rest.find('?') != string::npos || rest.find('#') != string::npos) {
		throw InvalidInputException(
		    "rvbbit: a raw model address cannot contain a query string or fragment. Put the key in userinfo "
		    "(http://KEY@host:port/model) if the server needs one.");
	}
	string userinfo;
	auto at = rest.find('@');
	auto slash = rest.find('/');
	if (at != string::npos && (slash == string::npos || at < slash)) {
		userinfo = rest.substr(0, at);
		rest = rest.substr(at + 1);
		slash = rest.find('/');
	}
	if (slash == string::npos) {
		throw InvalidInputException(
		    "rvbbit: a raw model address needs a model id after the host, as in http://192.168.1.50:8000/jev-local");
	}
	auto authority = rest.substr(0, slash);
	auto path = rest.substr(slash + 1);
	while (!path.empty() && path.back() == '/') {
		path.pop_back();
	}
	if (authority.empty() || path.empty()) {
		throw InvalidInputException(
		    "rvbbit: a raw model address needs a host and a model id, as in http://192.168.1.50:8000/jev-local");
	}
	if (authority.find(' ') != string::npos || path.find(' ') != string::npos) {
		throw InvalidInputException("rvbbit: a raw model address cannot contain spaces");
	}
	string host = authority;
	if (!authority.empty() && authority.front() == '[') {
		auto end = authority.find(']');
		if (end == string::npos) {
			throw InvalidInputException("rvbbit: a raw model address has an unterminated IPv6 host");
		}
		host = authority.substr(0, end + 1);
		auto port = authority.substr(end + 1);
		if (!port.empty()) {
			if (port.front() != ':' || port.size() < 2) {
				throw InvalidInputException("rvbbit: a raw model address has a bad port");
			}
			port = port.substr(1);
			for (auto ch : port) {
				if (!std::isdigit(static_cast<unsigned char>(ch))) {
					throw InvalidInputException("rvbbit: a raw model address has a bad port");
				}
			}
			auto number = std::stoi(port);
			if (number < 1 || number > 65535) {
				throw InvalidInputException("rvbbit: a raw model address port must be 1..65535");
			}
		}
	} else {
		auto colon = authority.rfind(':');
		if (colon != string::npos) {
			host = authority.substr(0, colon);
			auto port = authority.substr(colon + 1);
			if (host.empty() || port.empty()) {
				throw InvalidInputException("rvbbit: a raw model address has a bad port");
			}
			for (auto ch : port) {
				if (!std::isdigit(static_cast<unsigned char>(ch))) {
					throw InvalidInputException("rvbbit: a raw model address has a bad port");
				}
			}
			auto number = std::stoi(port);
			if (number < 1 || number > 65535) {
				throw InvalidInputException("rvbbit: a raw model address port must be 1..65535");
			}
		}
	}
	if (host.empty()) {
		throw InvalidInputException("rvbbit: a raw model address needs a host");
	}
	RawAddress raw;
	raw.base_url = scheme + "://" + authority;
	raw.host = authority;
	raw.model_id = path;
	if (!userinfo.empty()) {
		auto colon = userinfo.find(':');
		raw.api_key = colon == string::npos ? userinfo : userinfo.substr(colon + 1);
	}
	return raw;
}

//! name:model when `name` is a provider name and no slash appears before the colon.
//! OpenRouter ids such as typesafe/jev-1.13 and typesafe/jev:1.13 keep the slash first.
bool SplitProvider(const string &text, string &name, string &model) {
	auto colon = text.find(':');
	if (colon == string::npos || colon == 0) {
		return false;
	}
	auto slash = text.find('/');
	if (slash != string::npos && slash < colon) {
		return false;
	}
	name = text.substr(0, colon);
	model = text.substr(colon + 1);
	if (!IsProviderName(name) || TrimCopy(model).empty()) {
		return false;
	}
	model = TrimCopy(model);
	return true;
}

string SecretString(const KeyValueSecret &secret, const char *key) {
	auto value = secret.TryGetValue(Identifier(key), false);
	if (value.IsNull()) {
		return "";
	}
	return TrimCopy(value.ToString());
}

ResolvedTarget FromProviderSecret(ClientContext &context, const string &name, const string &model_id,
                                  const string &role, const RuntimeSettings &settings) {
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto entry = SecretManager::Get(context).GetSecretByName(transaction, name);
	if (!entry || !entry->secret) {
		throw InvalidInputException("rvbbit: no provider secret named '" + name +
		                            "'. CREATE SECRET " + name +
		                            " (TYPE rvbbit_provider, BASE_URL '...', API 'openai').");
	}
	if (entry->secret->GetType() != "rvbbit_provider") {
		throw InvalidInputException("rvbbit: secret '" + name + "' is not a rvbbit_provider");
	}
	auto &secret = entry->secret->Cast<KeyValueSecret>();
	ResolvedTarget target;
	target.provider = name;
	target.role = role;
	target.model_id = model_id;
	target.base_url = TrimSlash(SecretString(secret, "base_url"));
	if (target.base_url.empty()) {
		throw InvalidInputException("rvbbit: provider '" + name + "' needs BASE_URL");
	}
	if (target.base_url.find('@') != string::npos) {
		throw InvalidInputException("rvbbit: put the provider key in KEY, not in BASE_URL");
	}
	auto parsed = ParseRawAddress(target.base_url + "/x");
	if (parsed.model_id != "x") {
		throw InvalidInputException("rvbbit: provider BASE_URL is the origin only, such as http://3090:8000");
	}
	target.base_url = parsed.base_url;
	target.host = parsed.host;
	target.api_key = SecretString(secret, "key");
	if (target.api_key.empty()) {
		target.api_key = SecretString(secret, "api_key");
	}
	target.api = LowerCopy(SecretString(secret, "api"));
	if (target.api.empty()) {
		target.api = "openai";
	}
	if (target.api != "openai" && target.api != "openrouter") {
		throw InvalidInputException("rvbbit: provider '" + name + "' API must be openai or openrouter");
	}
	target.decisions = target.api == "openrouter";
	auto decisions = secret.TryGetValue(Identifier("decisions"), false);
	if (!decisions.IsNull()) {
		target.decisions = decisions.GetValue<bool>();
	}
	target.max_concurrency = settings.max_concurrency;
	auto cap = secret.TryGetValue(Identifier("max_concurrency"), false);
	if (!cap.IsNull()) {
		target.max_concurrency = cap.GetValue<int32_t>();
		if (target.max_concurrency < 1) {
			throw InvalidInputException("rvbbit: provider '" + name + "' MAX_CONCURRENCY must be at least 1");
		}
	}
	return target;
}

string RoleDefault(const string &role, const RuntimeSettings &settings, const ProviderConfig &openrouter) {
	if (role == "chat") {
		if (!settings.chat_model.empty()) {
			return settings.chat_model;
		}
		return openrouter.chat_model;
	}
	if (role == "embed") {
		if (!settings.embed_model.empty()) {
			return settings.embed_model;
		}
		return openrouter.embed_model;
	}
	if (role == "vision") {
		if (!settings.vision_model.empty()) {
			return settings.vision_model;
		}
		return DEFAULT_BOX_MODEL;
	}
	if (!settings.decision_model.empty()) {
		return settings.decision_model;
	}
	return openrouter.decision_model;
}

ResolvedTarget OpenRouterTarget(const ProviderConfig &openrouter, const RuntimeSettings &settings, const string &role,
                                string model_id) {
	ResolvedTarget target;
	target.provider = "openrouter";
	target.base_url = TrimSlash(openrouter.base_url.empty() ? string(DEFAULT_BASE_URL) : openrouter.base_url);
	auto parsed = ParseRawAddress(target.base_url + "/x");
	target.host = parsed.host;
	target.api_key = openrouter.api_key;
	target.api = "openrouter";
	target.decisions = true;
	target.role = role;
	target.max_concurrency = settings.max_concurrency;
	if (role == "embed") {
		model_id = CanonicalEmbedModel(model_id);
	}
	target.model_id = std::move(model_id);
	return target;
}

} // namespace

ResolvedTarget ResolveRole(ClientContext &context, const string &role, const string &model_override) {
	auto settings = LoadSettings(context);
	auto openrouter = ResolveProvider(context, settings);
	auto text = TrimCopy(model_override);
	if (text.empty()) {
		text = RoleDefault(role, settings, openrouter);
	}
	auto lower = LowerCopy(text);
	if (lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0) {
		auto raw = ParseRawAddress(text);
		ResolvedTarget target;
		target.provider = "raw";
		target.base_url = raw.base_url;
		target.host = raw.host;
		target.api_key = std::move(raw.api_key);
		target.model_id = std::move(raw.model_id);
		// Chat and embeddings on a raw host use the OpenAI paths. Decisions use
		// the OpenRouter decisions path on that same host.
		target.api = role == "decision" || role == "vision" ? "openrouter" : "openai";
		target.decisions = true;
		target.role = role;
		target.max_concurrency = settings.max_concurrency;
		return target;
	}
	string name;
	string model;
	if (SplitProvider(text, name, model)) {
		return FromProviderSecret(context, name, model, role, settings);
	}
	return OpenRouterTarget(openrouter, settings, role, text);
}

string TargetEndpoint(const ResolvedTarget &target, const string &kind) {
	if (kind == "chat") {
		if (target.api == "openai") {
			return target.base_url + "/v1/chat/completions";
		}
		return target.base_url + "/api/v1/chat/completions";
	}
	if (kind == "embed") {
		if (target.api == "openai") {
			return target.base_url + "/v1/embeddings";
		}
		return target.base_url + "/api/v1/embeddings";
	}
	return target.base_url + "/api/alpha/decisions";
}

bool TryDecisionViaChat(ClientContext &, const ResolvedTarget &, const string &, FetchResult &) {
	// Later this can POST a chat completion with a JSON schema built from the
	// decision questions and translate the structured result back. It is a
	// hook only: a provider without a decisions endpoint is still an error.
	return false;
}

string MissingDecisionsMessage(const ResolvedTarget &target) {
	return "rvbbit: provider '" + target.provider + "' has no decisions endpoint (API " + target.api +
	       "). Decisions use the OpenRouter format, POST " + target.base_url +
	       "/api/alpha/decisions. Set API 'openrouter', or DECISIONS true, on the provider secret. "
	       "A chat structured-output fallback is not implemented yet.";
}

} // namespace rvbbit
} // namespace duckdb
