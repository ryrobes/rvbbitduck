#include "engine.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <unordered_map>

namespace duckdb {
namespace rvbbit {

namespace {

constexpr idx_t kMaxDistinct = 48;
constexpr idx_t kChunk = 12;
constexpr idx_t kMaxChars = 400;

struct CollectionData;

//! One GROUP BY key. Every rvbbit aggregate over that key shares the flight so
//! their chat calls leave in one POST.
struct Flight {
	std::mutex mu;
	std::condition_variable cv;
	vector<CollectionData *> members;
	unordered_map<CollectionData *, string> results;
	bool started = false;
	bool done = false;
	string error;
};

struct CollectionData {
	vector<string> texts;
	string categories;
	string op;
	bool needs_categories = false;
	idx_t dropped = 0;
	shared_ptr<Flight> flight;

	~CollectionData() {
		if (!flight) {
			return;
		}
		std::lock_guard<std::mutex> lock(flight->mu);
		flight->members.erase(std::remove(flight->members.begin(), flight->members.end(), this), flight->members.end());
	}
};

struct QueryEpoch {
	std::mutex mu;
	// Set when a finalize claims the flights, not when the first state is built.
	// DuckDB can bind the next aggregate after the previous aggregate's states exist.
	// Marking the epoch used at init gave each aggregate its own POST.
	std::atomic<bool> claimed {false};
	vector<shared_ptr<Flight>> flights;
};

struct AggBind : FunctionData {
	ClientContext *context = nullptr;
	shared_ptr<QueryEpoch> epoch;
	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<AggBind>();
		copy->context = context;
		copy->epoch = epoch;
		return std::move(copy);
	}
	bool Equals(const FunctionData &) const override {
		return true;
	}
};

shared_ptr<QueryEpoch> EpochFor(ClientContext &context) {
	static std::mutex mu;
	static unordered_map<ClientContext *, shared_ptr<QueryEpoch>> slots;
	std::lock_guard<std::mutex> lock(mu);
	auto &slot = slots[&context];
	if (!slot || slot->claimed.load()) {
		slot = make_shared_ptr<QueryEpoch>();
	}
	return slot;
}

struct ThreadAlign {
	shared_ptr<QueryEpoch> epoch;
	const FunctionData *primary = nullptr;
	unordered_map<const FunctionData *, idx_t> seen;
	vector<shared_ptr<Flight>> flights;
};

ThreadAlign &Aligner() {
	thread_local ThreadAlign tls;
	return tls;
}

void LinkFlight(const FunctionData *bind, const shared_ptr<QueryEpoch> &epoch, CollectionData *data) {
	auto &tls = Aligner();
	if (tls.epoch != epoch) {
		tls = ThreadAlign();
		tls.epoch = epoch;
	}
	if (!tls.primary) {
		tls.primary = bind;
	}
	auto ordinal = tls.seen[bind]++;
	auto before = tls.flights.size();
	while (tls.flights.size() <= ordinal) {
		tls.flights.push_back(make_shared_ptr<Flight>());
	}
	if (tls.flights.size() > before) {
		std::lock_guard<std::mutex> lock(epoch->mu);
		for (idx_t i = before; i < tls.flights.size(); i++) {
			epoch->flights.push_back(tls.flights[i]);
		}
	}
	data->flight = tls.flights[ordinal];
	std::lock_guard<std::mutex> lock(data->flight->mu);
	data->flight->members.push_back(data);
}

idx_t StateSize(AggregateStateInput &) {
	return sizeof(CollectionData *);
}

void InitState(AggregateStateInput &input, data_ptr_t *states, idx_t count) {
	string op;
	bool needs = false;
	shared_ptr<QueryEpoch> epoch;
	const FunctionData *bind_key = nullptr;
	if (input.bind_data) {
		auto &bind = input.bind_data->Cast<AggBind>();
		epoch = bind.epoch;
		bind_key = input.bind_data.get();
		op = input.function.GetName().GetIdentifierName();
		if (op == "collection_themes") {
			op = "themes";
		}
		needs = op == "classify_collection";
	}
	for (idx_t i = 0; i < count; i++) {
		auto slot = reinterpret_cast<CollectionData **>(states[i]);
		auto data = new CollectionData();
		data->op = op;
		data->needs_categories = needs;
		*slot = data;
		if (bind_key && epoch) {
			LinkFlight(bind_key, epoch, data);
		}
	}
}

void DestroyState(Vector &state, AggregateInputData &, idx_t count) {
	UnifiedVectorFormat format;
	state.ToUnifiedFormat(format);
	auto slots = const_cast<CollectionData ***>(UnifiedVectorFormat::GetData<CollectionData **>(format));
	for (idx_t i = 0; i < count; i++) {
		auto slot = slots[format.sel->get_index(i)];
		if (!slot || !*slot) {
			continue;
		}
		delete *slot;
		*slot = nullptr;
	}
}

CollectionData *SlotAt(UnifiedVectorFormat &format, idx_t row) {
	auto slots = UnifiedVectorFormat::GetData<CollectionData **>(format);
	auto slot = slots[format.sel->get_index(row)];
	return slot ? *slot : nullptr;
}

void AddText(CollectionData &state, string text) {
	if (text.empty()) {
		return;
	}
	if (text.size() > kMaxChars) {
		text.resize(kMaxChars);
	}
	for (auto &existing : state.texts) {
		if (existing == text) {
			return;
		}
	}
	if (state.texts.size() >= kMaxDistinct) {
		state.dropped++;
		return;
	}
	state.texts.push_back(std::move(text));
}

void Update(Vector inputs[], AggregateInputData &, idx_t input_count, Vector &state, idx_t count) {
	UnifiedVectorFormat text_format;
	UnifiedVectorFormat state_format;
	inputs[0].ToUnifiedFormat(text_format);
	state.ToUnifiedFormat(state_format);
	auto text_data = UnifiedVectorFormat::GetData<string_t>(text_format);
	UnifiedVectorFormat category_format;
	const string_t *category_data = nullptr;
	if (input_count > 1) {
		inputs[1].ToUnifiedFormat(category_format);
		category_data = UnifiedVectorFormat::GetData<string_t>(category_format);
	}
	for (idx_t row = 0; row < count; row++) {
		auto group = SlotAt(state_format, row);
		if (!group) {
			continue;
		}
		auto text_index = text_format.sel->get_index(row);
		if (text_format.validity.RowIsValid(text_index)) {
			AddText(*group, text_data[text_index].GetString());
		}
		if (category_data && group->categories.empty()) {
			auto category_index = category_format.sel->get_index(row);
			if (category_format.validity.RowIsValid(category_index)) {
				group->categories = category_data[category_index].GetString();
			}
		}
	}
}

void Combine(Vector &source, Vector &combined, AggregateInputData &, idx_t count) {
	UnifiedVectorFormat from_format;
	UnifiedVectorFormat into_format;
	source.ToUnifiedFormat(from_format);
	combined.ToUnifiedFormat(into_format);
	for (idx_t row = 0; row < count; row++) {
		auto src = SlotAt(from_format, row);
		auto dst = SlotAt(into_format, row);
		if (!src || !dst || src == dst) {
			continue;
		}
		for (auto &text : src->texts) {
			AddText(*dst, text);
		}
		dst->dropped += src->dropped;
		if (dst->categories.empty()) {
			dst->categories = src->categories;
		}
	}
}

string JoinTexts(const vector<string> &texts) {
	string joined;
	for (auto &text : texts) {
		if (!joined.empty()) {
			joined += "\n";
		}
		joined += "- ";
		joined += text;
	}
	return joined;
}

struct Piece {
	string op;
	vector<string> texts;
	string categories;
	bool skip = false;
};

vector<string> JudgeAll(ClientContext &context, vector<Piece> pieces) {
	vector<string> answers(pieces.size());
	vector<char> done(pieces.size(), 0);
	for (idx_t i = 0; i < pieces.size(); i++) {
		if (pieces[i].skip || pieces[i].texts.empty()) {
			done[i] = 1;
		}
	}
	while (true) {
		vector<OperatorCall> calls;
		vector<idx_t> owner;
		bool pending = false;
		for (idx_t i = 0; i < pieces.size(); i++) {
			if (done[i]) {
				continue;
			}
			pending = true;
			auto &texts = pieces[i].texts;
			idx_t parts = (texts.size() + kChunk - 1) / kChunk;
			for (idx_t part = 0; part < parts; part++) {
				auto start = part * kChunk;
				auto end = std::min<idx_t>(texts.size(), start + kChunk);
				vector<string> chunk(texts.begin() + static_cast<ptrdiff_t>(start),
				                     texts.begin() + static_cast<ptrdiff_t>(end));
				OperatorCall call;
				call.name = pieces[i].op;
				call.inputs = Json::Object();
				call.inputs.Set("text", Json::String(JoinTexts(chunk)));
				if (!pieces[i].categories.empty()) {
					call.inputs.Set("categories", Json::String(pieces[i].categories));
				}
				calls.push_back(std::move(call));
				owner.push_back(i);
			}
		}
		if (!pending) {
			break;
		}
		auto outputs = EvaluateOperators(context, std::move(calls));
		vector<vector<string>> next(pieces.size());
		for (idx_t n = 0; n < outputs.size(); n++) {
			if (!outputs[n].empty()) {
				next[owner[n]].push_back(std::move(outputs[n]));
			}
		}
		for (idx_t i = 0; i < pieces.size(); i++) {
			if (done[i]) {
				continue;
			}
			if (pieces[i].texts.size() <= kChunk) {
				answers[i] = next[i].empty() ? string() : next[i][0];
				done[i] = 1;
				continue;
			}
			pieces[i].texts = std::move(next[i]);
			if (pieces[i].texts.empty()) {
				done[i] = 1;
			}
		}
	}
	return answers;
}

struct SnapshotMember {
	CollectionData *member = nullptr;
	string op;
	vector<string> texts;
	string categories;
	bool needs_categories = false;
};

void FinishFlights(ClientContext &context, const vector<shared_ptr<Flight>> &leaders) {
	if (leaders.empty()) {
		return;
	}
	vector<SnapshotMember> snaps;
	vector<Flight *> owner;
	for (auto &flight : leaders) {
		std::lock_guard<std::mutex> lock(flight->mu);
		for (auto *member : flight->members) {
			if (!member || member->texts.empty()) {
				continue;
			}
			SnapshotMember snap;
			snap.member = member;
			snap.op = member->op;
			snap.texts = member->texts;
			snap.categories = member->categories;
			snap.needs_categories = member->needs_categories;
			snaps.push_back(std::move(snap));
			owner.push_back(flight.get());
		}
	}
	auto fail = [&](const string &message) {
		for (auto &flight : leaders) {
			std::lock_guard<std::mutex> lock(flight->mu);
			flight->error = message;
			flight->done = true;
			flight->cv.notify_all();
		}
	};
	try {
		vector<Piece> pieces;
		pieces.reserve(snaps.size());
		for (auto &snap : snaps) {
			if (snap.needs_categories && snap.categories.empty()) {
				throw InvalidInputException("classify_collection needs a category list");
			}
			Piece piece;
			piece.op = snap.op;
			piece.texts = snap.texts;
			piece.categories = snap.categories;
			pieces.push_back(std::move(piece));
		}
		auto answers = JudgeAll(context, std::move(pieces));
		unordered_map<Flight *, unordered_map<CollectionData *, string>> by_flight;
		for (idx_t i = 0; i < answers.size(); i++) {
			by_flight[owner[i]][snaps[i].member] = answers[i];
		}
		for (auto &flight : leaders) {
			std::lock_guard<std::mutex> lock(flight->mu);
			flight->results = std::move(by_flight[flight.get()]);
			flight->done = true;
			flight->cv.notify_all();
		}
	} catch (const std::exception &ex) {
		fail(ex.what());
		throw;
	}
}

string AnswerFor(CollectionData *group) {
	if (!group->flight) {
		vector<Piece> pieces(1);
		pieces[0].op = group->op;
		pieces[0].texts = group->texts;
		pieces[0].categories = group->categories;
		if (group->needs_categories && group->categories.empty()) {
			throw InvalidInputException("classify_collection needs a category list");
		}
		// Solo path still needs a context. Callers with a flight never get here.
		throw InvalidInputException("rvbbit aggregate is missing its group flight");
	}
	std::lock_guard<std::mutex> lock(group->flight->mu);
	if (!group->flight->error.empty()) {
		throw InvalidInputException(group->flight->error);
	}
	auto found = group->flight->results.find(group);
	if (found == group->flight->results.end()) {
		return "";
	}
	return found->second;
}

vector<shared_ptr<Flight>> ClaimFlights(const shared_ptr<QueryEpoch> &epoch) {
	vector<shared_ptr<Flight>> leaders;
	if (!epoch) {
		return leaders;
	}
	std::lock_guard<std::mutex> lock(epoch->mu);
	epoch->claimed.store(true);
	for (auto &flight : epoch->flights) {
		std::lock_guard<std::mutex> flight_lock(flight->mu);
		if (flight->started || flight->done) {
			continue;
		}
		flight->started = true;
		leaders.push_back(flight);
	}
	return leaders;
}

void WaitFlight(Flight &flight) {
	std::unique_lock<std::mutex> lock(flight.mu);
	flight.cv.wait(lock, [&] { return flight.done; });
	if (!flight.error.empty()) {
		throw InvalidInputException(flight.error);
	}
}

vector<string> AnswersFor(ClientContext &context, const shared_ptr<QueryEpoch> &epoch,
                          const vector<CollectionData *> &groups) {
	// DuckDB finalizes one group at a time. The first call claims every group in the
	// statement so the chat POST covers every aggregate and every region together.
	FinishFlights(context, ClaimFlights(epoch));
	for (auto *group : groups) {
		if (group && group->flight) {
			WaitFlight(*group->flight);
		}
	}
	vector<string> answers(groups.size());
	for (idx_t row = 0; row < groups.size(); row++) {
		auto group = groups[row];
		if (!group || group->texts.empty()) {
			continue;
		}
		answers[row] = AnswerFor(group);
	}
	return answers;
}

unique_ptr<FunctionData> Bind(BindAggregateFunctionInput &input) {
	auto data = make_uniq<AggBind>();
	data->context = &input.GetClientContext();
	data->epoch = EpochFor(data->context ? *data->context : input.GetClientContext());
	return std::move(data);
}

vector<CollectionData *> GroupsOf(Vector &state, idx_t count) {
	UnifiedVectorFormat format;
	state.ToUnifiedFormat(format);
	vector<CollectionData *> groups(count);
	for (idx_t row = 0; row < count; row++) {
		groups[row] = SlotAt(format, row);
	}
	return groups;
}

void WriteText(Vector &result, idx_t offset, idx_t row, const string &answer, bool present) {
	if (!present) {
		result.SetValue(offset + row, Value(result.GetType()));
		return;
	}
	result.SetValue(offset + row, Value(answer));
}

void FinalizeText(Vector &state, AggregateFinalizeInputData &input, Vector &result, idx_t count, idx_t offset) {
	if (!input.bind_data) {
		throw InvalidInputException("rvbbit aggregate is missing its bind data");
	}
	auto &bound = input.bind_data->Cast<AggBind>();
	auto groups = GroupsOf(state, count);
	auto answers = AnswersFor(*bound.context, bound.epoch, groups);
	for (idx_t row = 0; row < count; row++) {
		auto group = groups[row];
		WriteText(result, offset, row, answers[row], group && !group->texts.empty());
	}
}

// DuckDB treats two aggregates as the same function when every callback address matches.
// It does not compare the function name. MSVC /OPT:ICF folds identical function bodies
// onto one address, which merged summarize_collection and consensus (both VARCHAR -> VARCHAR)
// and dropped one POST. Each finalizer touches its own volatile so the machine code differs.
static volatile int finalize_classify_keep;
static volatile int finalize_summary_keep;
static volatile int finalize_consensus_keep;

void FinalizeClassify(Vector &state, AggregateFinalizeInputData &input, Vector &result, idx_t count, idx_t offset) {
	finalize_classify_keep = finalize_classify_keep + 1;
	FinalizeText(state, input, result, count, offset);
}
void FinalizeSummary(Vector &state, AggregateFinalizeInputData &input, Vector &result, idx_t count, idx_t offset) {
	finalize_summary_keep = finalize_summary_keep + 1;
	FinalizeText(state, input, result, count, offset);
}
void FinalizeConsensus(Vector &state, AggregateFinalizeInputData &input, Vector &result, idx_t count, idx_t offset) {
	finalize_consensus_keep = finalize_consensus_keep + 1;
	FinalizeText(state, input, result, count, offset);
}

void FinalizeThemes(Vector &state, AggregateFinalizeInputData &input, Vector &result, idx_t count, idx_t offset) {
	if (!input.bind_data) {
		throw InvalidInputException("rvbbit aggregate is missing its bind data");
	}
	auto &bound = input.bind_data->Cast<AggBind>();
	auto groups = GroupsOf(state, count);
	auto answers = AnswersFor(*bound.context, bound.epoch, groups);
	for (idx_t row = 0; row < count; row++) {
		auto group = groups[row];
		if (!group || group->texts.empty()) {
			result.SetValue(offset + row, Value(result.GetType()));
			continue;
		}
		vector<Value> labels;
		try {
			auto parsed = Json::Parse(answers[row]);
			if (parsed.IsArray()) {
				for (auto &item : parsed.arr) {
					if (item.IsString() && !item.str.empty()) {
						labels.push_back(Value(item.str));
					}
				}
			}
		} catch (const std::exception &) {
		}
		if (labels.empty() && !answers[row].empty()) {
			labels.push_back(Value(answers[row]));
		}
		result.SetValue(offset + row, Value::LIST(LogicalType::VARCHAR, std::move(labels)));
	}
}

AggregateFunction MakeAggregate(const char *name, vector<LogicalType> args, LogicalType ret,
                                aggregate_finalize_t finalize) {
	AggregateFunction function(Identifier(name), std::move(args), std::move(ret), StateSize, InitState, Update, Combine,
	                           finalize, FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr, Bind, DestroyState);
	function.SetVolatile();
	function.SetFallible();
	return function;
}

} // namespace

void RegisterAggregateOperators(ExtensionLoader &loader) {
	loader.RegisterFunction(MakeAggregate("classify_collection", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                      LogicalType::VARCHAR, FinalizeClassify));
	loader.RegisterFunction(
	    MakeAggregate("summarize_collection", {LogicalType::VARCHAR}, LogicalType::VARCHAR, FinalizeSummary));
	loader.RegisterFunction(
	    MakeAggregate("consensus", {LogicalType::VARCHAR}, LogicalType::VARCHAR, FinalizeConsensus));
	loader.RegisterFunction(MakeAggregate("collection_themes", {LogicalType::VARCHAR},
	                                      LogicalType::LIST(LogicalType::VARCHAR), FinalizeThemes));
}

} // namespace rvbbit
} // namespace duckdb
