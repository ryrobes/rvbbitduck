#include "engine.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/planner.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace duckdb {
namespace rvbbit {

namespace {

thread_local int explain_cost_depth = 0;

struct DepthGuard {
	DepthGuard() {
		if (explain_cost_depth > 0) {
			throw InvalidInputException("rvbbit.explain_cost cannot estimate a query that calls rvbbit.explain_cost");
		}
		++explain_cost_depth;
	}
	~DepthGuard() {
		--explain_cost_depth;
	}
};

void AddNote(string &note, const string &extra) {
	if (extra.empty()) {
		return;
	}
	if (!note.empty()) {
		note += "; ";
	}
	note += extra;
}

string Preview(string text) {
	if (text.size() > 80) {
		text.resize(77);
		text += "...";
	}
	return text;
}

string IdentName(const Identifier &name) {
	return name.GetIdentifierName();
}

bool KnownCost(const string &name) {
	static const char *names[] = {"truth",
	                              "truth_score",
	                              "choose",
	                              "decide",
	                              "locate",
	                              "truth_rank",
	                              "prompt",
	                              "means",
	                              "about",
	                              "summarize",
	                              "classify",
	                              "extract",
	                              "condense",
	                              "sentiment",
	                              "contradicts",
	                              "supports",
	                              "implies",
	                              "clean_year",
	                              "redact",
	                              "headline",
	                              "safe_classify",
	                              "themes",
	                              "tags",
	                              "aspects",
	                              "entities",
	                              "keyphrases",
	                              "exec",
	                              "embed",
	                              "similarity",
	                              "nearest_label",
	                              "embed_index",
	                              "decision_tree",
	                              "decision_tree_batch",
	                              "run_tree",
	                              "semantic_case",
	                              "classify_collection",
	                              "summarize_collection",
	                              "consensus",
	                              "collection_themes",
	                              "mcp_call",
	                              "mcp_text",
	                              "mcp_probe",
	                              "mcp_rows",
	                              "mcp_tools",
	                              "mcp_resources",
	                              "knn_text",
	                              "topics",
	                              "dedupe_groups",
	                              "diff",
	                              nullptr};
	for (auto *item = names; *item; ++item) {
		if (name == *item) {
			return true;
		}
	}
	return false;
}

bool IsRvbbit(const string &schema, const string &name) {
	if (schema == "rvbbit") {
		return true;
	}
	return schema.empty() && KnownCost(name);
}

bool TryFoldTree(const Expression &expr, string &out) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &fun = expr.Cast<BoundFunctionExpression>();
	auto name = IdentName(fun.Function().GetName());
	if (!IsRvbbit(IdentName(fun.Function().GetSchemaName()), name)) {
		return false;
	}
	auto const_string = [](const Expression &child, string &text) {
		if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return false;
		}
		auto &value = child.Cast<BoundConstantExpression>().GetValue();
		if (value.IsNull() || value.type().id() != LogicalTypeId::VARCHAR) {
			return false;
		}
		text = StringValue::Get(value);
		return true;
	};
	if (name == "leaf") {
		if (fun.GetChildren().empty()) {
			return false;
		}
		string label;
		if (!const_string(*fun.GetChildren()[0], label) && !TryFoldTree(*fun.GetChildren()[0], label)) {
			return false;
		}
		if (!const_string(*fun.GetChildren()[0], label)) {
			return false;
		}
		Json node = Json::Object();
		node.Set("kind", Json::String("leaf"));
		node.Set("label", Json::String(label));
		out = node.Dump();
		return true;
	}
	if (name == "branch") {
		if (fun.GetChildren().size() < 3) {
			return false;
		}
		string question;
		string yes;
		string no;
		if (!const_string(*fun.GetChildren()[0], question)) {
			return false;
		}
		if (!const_string(*fun.GetChildren()[1], yes) && !TryFoldTree(*fun.GetChildren()[1], yes)) {
			return false;
		}
		if (!const_string(*fun.GetChildren()[2], no) && !TryFoldTree(*fun.GetChildren()[2], no)) {
			return false;
		}
		double threshold = 0.5;
		if (fun.GetChildren().size() > 3 &&
		    fun.GetChildren()[3]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			auto &value = fun.GetChildren()[3]->Cast<BoundConstantExpression>().GetValue();
			if (!value.IsNull()) {
				threshold = value.GetValue<double>();
			}
		}
		Json node = Json::Object();
		node.Set("kind", Json::String("branch"));
		node.Set("question", Json::String(question));
		try {
			node.Set("yes", Json::Parse(yes));
			node.Set("no", Json::Parse(no));
		} catch (const std::exception &) {
			return false;
		}
		node.Set("threshold", Json::Number(threshold));
		out = node.Dump();
		return true;
	}
	return false;
}

ExplainArg ArgFrom(const Expression &expr) {
	ExplainArg arg;
	arg.type = expr.GetReturnType();
	string folded;
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		arg.constant = true;
		arg.value = expr.Cast<BoundConstantExpression>().GetValue();
		arg.preview = Preview(arg.value.ToString());
		return arg;
	}
	if (TryFoldTree(expr, folded)) {
		arg.constant = true;
		arg.value = Value(folded);
		arg.type = LogicalType::VARCHAR;
		arg.preview = Preview(folded);
		return arg;
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		arg.column = true;
		auto name = expr.Cast<BoundColumnRefExpression>().GetName().GetIdentifierName();
		arg.preview = name.empty() ? expr.ToString() : name;
		return arg;
	}
	arg.preview = Preview(expr.ToString());
	return arg;
}

string ArgSource(const vector<ExplainArg> &args) {
	vector<string> parts;
	for (auto &arg : args) {
		string kind = arg.constant ? "constant" : arg.column ? "column" : "expression";
		if (std::find(parts.begin(), parts.end(), kind) == parts.end()) {
			parts.push_back(kind);
		}
	}
	if (parts.empty()) {
		return "constant";
	}
	string out;
	for (auto &part : parts) {
		if (!out.empty()) {
			out += ",";
		}
		out += part;
	}
	return out;
}

string ArgPreview(const vector<ExplainArg> &args) {
	string out;
	for (auto &arg : args) {
		if (!out.empty()) {
			out += ", ";
		}
		out += arg.preview;
		if (out.size() > 160) {
			out.resize(157);
			out += "...";
			break;
		}
	}
	return out;
}

bool HasColumn(const vector<ExplainArg> &args) {
	for (auto &arg : args) {
		if (!arg.constant) {
			return true;
		}
	}
	return false;
}

double Card(const LogicalOperator &op) {
	return static_cast<double>(op.estimated_cardinality);
}

double ReductionCalls(double texts) {
	if (texts <= 0) {
		return 0;
	}
	texts = std::min(texts, 48.0);
	double calls = 0;
	for (int guard = 0; guard < 8 && texts > 0; guard++) {
		double batches = std::ceil(texts / 12.0);
		calls += batches;
		if (texts <= 12.0) {
			break;
		}
		texts = batches;
	}
	return calls;
}

struct Site {
	string node_type;
	string function;
	string model;
	string arg_source;
	string args_preview;
	double est_rows = 0;
	ExplainProbe probe;
	string notes;
	bool mcp = false;
	bool aggregate = false;
};

struct LedgerStats {
	idx_t rows = 0;
	idx_t hits = 0;
	idx_t usage_rows = 0;
	double prompt = 0;
	double completion = 0;
	int64_t cost_nano = 0;
	idx_t latency_rows = 0;
	double latency = 0;
};

struct PlanWalk {
	ClientContext &context;
	vector<Site> sites;
	unordered_map<string, LedgerStats> ledger;

	explicit PlanWalk(ClientContext &context_p) : context(context_p) {
		for (auto &row : LedgerSnapshot(context)) {
			if (row.kind.empty()) {
				continue;
			}
			auto &stats = ledger[row.kind + "\n" + row.model];
			stats.rows++;
			if (row.cache_hit) {
				stats.hits++;
				continue;
			}
			stats.latency_rows++;
			stats.latency += static_cast<double>(row.latency_ms);
			if (row.prompt_tokens > 0 || row.completion_tokens > 0 || row.cost_nano > 0) {
				stats.usage_rows++;
				stats.prompt += static_cast<double>(row.prompt_tokens);
				stats.completion += static_cast<double>(row.completion_tokens);
				stats.cost_nano += row.cost_nano;
			}
		}
	}

	LedgerStats StatsFor(const string &kind, const string &model) const {
		auto found = ledger.find(kind + "\n" + model);
		if (found != ledger.end()) {
			return found->second;
		}
		return {};
	}

	void Add(Site site) {
		if (site.function == "explain_cost") {
			throw InvalidInputException("rvbbit.explain_cost cannot estimate a query that calls rvbbit.explain_cost");
		}
		sites.push_back(std::move(site));
	}

	void RecordCall(const string &node, const string &function, const vector<ExplainArg> &args, double rows,
	                ExplainProbe probe, const string &extra) {
		Site site;
		site.node_type = node;
		site.function = function;
		site.model = probe.model;
		site.arg_source = ArgSource(args);
		site.args_preview = ArgPreview(args);
		site.est_rows = rows;
		site.probe = std::move(probe);
		site.notes = extra;
		site.mcp = site.probe.kind == "mcp";
		if (HasColumn(args) && site.probe.prompt_chars == 0) {
			AddNote(site.notes, "column text length is unknown");
		}
		Add(std::move(site));
	}

	void RecordFunction(const BoundFunctionExpression &fun, const string &node, double rows, const string &extra) {
		auto name = IdentName(fun.Function().GetName());
		if (!IsRvbbit(IdentName(fun.Function().GetSchemaName()), name) || !KnownCost(name)) {
			return;
		}
		vector<ExplainArg> args;
		args.reserve(fun.GetChildren().size());
		for (auto &child : fun.GetChildren()) {
			args.push_back(ArgFrom(*child));
		}
		ExplainProbe probe;
		if (name == "prompt") {
			probe = ProbePromptFunction(context, args);
		} else if (name == "truth" || name == "truth_score" || name == "choose" || name == "decide" ||
		           name == "locate" || name == "truth_rank") {
			probe = ProbeDecisionFunction(context, name, args);
		} else if (name == "decision_tree" || name == "decision_tree_batch" || name == "run_tree" ||
		           name == "semantic_case") {
			probe = ProbeTreeFunction(context, name, args);
		} else if (name == "embed" || name == "similarity" || name == "nearest_label" || name == "embed_index") {
			probe = ProbeEmbedFunction(context, name, args);
		} else if (name == "mcp_call" || name == "mcp_text" || name == "mcp_probe") {
			probe.kind = "mcp";
			probe.invocations = 1;
			if (!args.empty() && args[0].constant && !args[0].value.IsNull()) {
				probe.model = args[0].value.ToString();
			}
			probe.note = "MCP invocation estimate only";
		} else {
			probe = ProbeOperatorFunction(context, name, args);
		}
		RecordCall(node, name, args, rows, std::move(probe), extra);
	}

	void RecordAggregate(const BoundAggregateExpression &fun, const string &node, double groups, double input_rows) {
		auto name = IdentName(fun.Function().GetName());
		if (!IsRvbbit(IdentName(fun.Function().GetSchemaName()), name) || !KnownCost(name)) {
			return;
		}
		string mapped = name;
		if (name == "collection_themes") {
			mapped = "themes";
		}
		vector<ExplainArg> args;
		for (auto &child : fun.GetChildren()) {
			args.push_back(ArgFrom(*child));
		}
		ExplainArg column;
		column.column = true;
		column.type = LogicalType::VARCHAR;
		column.preview = "group";
		vector<ExplainArg> probe_args {column};
		if (args.size() > 1) {
			probe_args.push_back(args[1]);
		}
		auto probe = ProbeOperatorFunction(context, mapped, probe_args);
		probe.exact = false;
		probe.cached = false;
		double per_group = groups > 0 ? input_rows / groups : 0;
		probe.invocations = ReductionCalls(per_group);
		probe.kind = "chat";
		probe.note = "aggregate estimated by group and batch count, not by rows";
		AddNote(probe.note, "distinct texts unknown; using the row count capped at 48");
		Site site;
		site.node_type = node;
		site.function = name;
		site.model = probe.model;
		site.arg_source = ArgSource(args);
		site.args_preview = ArgPreview(args);
		site.est_rows = groups;
		site.aggregate = true;
		site.probe = std::move(probe);
		Add(std::move(site));
	}
};

struct Frame {
	string node;
	double rows = 0;
	double input_rows = 0;
	double groups = 0;
	string limit_note;
	bool aggregate_op = false;
};

void WalkExpr(PlanWalk &walk, Expression &expr, const Frame &frame) {
	Frame child = frame;
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE) {
		child.rows = frame.input_rows;
	}
	ExpressionIterator::EnumerateChildren(expr, [&](Expression &nested) { WalkExpr(walk, nested, child); });
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_AGGREGATE) {
		walk.RecordAggregate(expr.Cast<BoundAggregateExpression>(), frame.node, frame.groups, frame.input_rows);
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		walk.RecordFunction(expr.Cast<BoundFunctionExpression>(), frame.node, frame.rows, frame.limit_note);
	}
}

vector<string> TextsOf(const Value &value) {
	vector<string> texts;
	if (value.IsNull()) {
		return texts;
	}
	if (value.type().id() == LogicalTypeId::VARCHAR) {
		texts.push_back(StringValue::Get(value));
		return texts;
	}
	if (value.type().id() == LogicalTypeId::LIST) {
		for (auto &child : ListValue::GetChildren(value)) {
			if (!child.IsNull() && child.type().id() == LogicalTypeId::VARCHAR) {
				texts.push_back(StringValue::Get(child));
			}
		}
	}
	return texts;
}

void WalkOperator(PlanWalk &walk, LogicalOperator &op, optional_idx cap, idx_t limit_label) {
	optional_idx child_cap;
	idx_t child_label = 0;
	if (op.type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &limit = op.Cast<LogicalLimit>();
		if (limit.limit_val.Type() == LimitNodeType::CONSTANT_VALUE) {
			idx_t count = limit.limit_val.GetConstantValue();
			idx_t offset = 0;
			if (limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE) {
				offset = limit.offset_val.GetConstantValue();
			}
			idx_t need = count + offset;
			if (cap.IsValid()) {
				need = std::min(need, cap.GetIndex());
			}
			child_cap = need;
			child_label = count;
		}
	} else if (op.type == LogicalOperatorType::LOGICAL_PROJECTION || op.type == LogicalOperatorType::LOGICAL_GET ||
	           op.type == LogicalOperatorType::LOGICAL_DUMMY_SCAN ||
	           op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET ||
	           op.type == LogicalOperatorType::LOGICAL_CHUNK_GET ||
	           op.type == LogicalOperatorType::LOGICAL_DELIM_GET) {
		child_cap = cap;
		child_label = limit_label;
	}

	Frame frame;
	frame.input_rows = op.children.empty() ? Card(op) : Card(*op.children[0]);
	frame.rows = Card(op);
	if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
		frame.node = "FILTER";
		frame.rows = frame.input_rows;
	} else if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
		frame.node = "PROJECTION";
		// LIMIT is often not pushed through a volatile function, and the scan's
		// cardinality estimate may already be the limited one. Cap here either way.
		if (cap.IsValid()) {
			frame.rows = std::min(frame.rows, static_cast<double>(cap.GetIndex()));
			auto shown = limit_label > 0 ? limit_label : cap.GetIndex();
			frame.limit_note = "LIMIT " + std::to_string(shown) + " applied above volatile projection";
		}
	} else if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		frame.node = "AGGREGATE";
		frame.aggregate_op = true;
		frame.groups = Card(op);
		frame.rows = frame.input_rows;
	} else if (op.type == LogicalOperatorType::LOGICAL_GET) {
		frame.node = "TABLE_FUNCTION";
	} else if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
	           op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT ||
	           op.type == LogicalOperatorType::LOGICAL_DELIM_JOIN) {
		frame.node = "JOIN";
	} else {
		frame.node = "PLAN";
	}

	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = op.Cast<LogicalGet>();
		auto name = IdentName(get.function.GetName());
		if (IsRvbbit(IdentName(get.function.GetSchemaName()), name) &&
		    (name == "knn_text" || name == "topics" || name == "dedupe_groups" || name == "diff")) {
			vector<string> texts;
			for (auto &param : get.parameters) {
				auto part = TextsOf(param);
				texts.insert(texts.end(), part.begin(), part.end());
			}
			vector<string> unique;
			for (auto &text : texts) {
				if (std::find(unique.begin(), unique.end(), text) == unique.end()) {
					unique.push_back(text);
				}
			}
			auto probe = ProbeEmbedTexts(walk.context, unique, "", "");
			double misses = probe.invocations;
			double chars = probe.prompt_chars;
			probe.invocations = unique.empty() ? 0 : misses / static_cast<double>(unique.size());
			probe.prompt_chars = unique.empty() ? 0 : chars / static_cast<double>(unique.size());
			Site site;
			site.node_type = "TABLE_FUNCTION";
			site.function = name;
			site.model = probe.model;
			site.arg_source = "constant";
			site.est_rows = static_cast<double>(unique.size());
			site.probe = std::move(probe);
			walk.Add(std::move(site));
		} else if (IsRvbbit(IdentName(get.function.GetSchemaName()), name) &&
		           (name == "mcp_rows" || name == "mcp_tools" || name == "mcp_resources")) {
			Site site;
			site.node_type = "TABLE_FUNCTION";
			site.function = name;
			site.mcp = true;
			site.arg_source = "constant";
			site.est_rows = 1;
			site.probe.kind = "mcp";
			site.probe.invocations = 1;
			site.probe.note = "MCP invocation estimate only";
			if (!get.parameters.empty() && !get.parameters[0].IsNull()) {
				site.model = get.parameters[0].ToString();
				site.probe.model = site.model;
				site.args_preview = Preview(get.parameters[0].ToString());
				if (get.parameters.size() > 1 && !get.parameters[1].IsNull()) {
					site.args_preview += ", " + Preview(get.parameters[1].ToString());
				}
			}
			walk.Add(std::move(site));
		}
	}

	LogicalOperatorVisitor::EnumerateExpressions(op, [&](unique_ptr<Expression> *child) {
		if (child && *child) {
			WalkExpr(walk, **child, frame);
		}
	});

	for (auto &child : op.children) {
		if (child) {
			WalkOperator(walk, *child, child_cap, child_label);
		}
	}
}

int Rank(const string &confidence) {
	if (confidence == "high") {
		return 3;
	}
	if (confidence == "medium") {
		return 2;
	}
	return 1;
}

string Worst(const string &left, const string &right) {
	return Rank(left) <= Rank(right) ? left : right;
}

struct OutRow {
	string node_type;
	string function;
	string model;
	string arg_source;
	string args_preview;
	double est_rows = 0;
	bool has_rows = false;
	bool has_rate = false;
	double cache_hit_rate = 0;
	double est_calls = 0;
	bool has_prompt = false;
	double est_prompt_tokens = 0;
	bool has_completion = false;
	double est_completion_tokens = 0;
	bool has_cost = false;
	double est_cost_usd = 0;
	bool has_latency = false;
	double est_latency_ms = 0;
	string confidence;
	string notes;
	bool mcp = false;
};

OutRow Price(const Site &site, const LedgerStats &stats) {
	OutRow row;
	row.node_type = site.node_type;
	row.function = site.function;
	row.model = site.model;
	row.arg_source = site.arg_source;
	row.args_preview = site.args_preview;
	row.est_rows = site.est_rows;
	row.has_rows = true;
	row.notes = site.notes;
	row.mcp = site.mcp;
	AddNote(row.notes, site.probe.note);

	bool history = stats.rows > 0;
	double rate = history ? static_cast<double>(stats.hits) / static_cast<double>(stats.rows) : 0;
	if (site.probe.exact && site.probe.cached) {
		row.est_calls = 0;
		row.has_rate = true;
		row.cache_hit_rate = 1;
	} else if (site.probe.exact) {
		row.est_calls = site.est_rows * site.probe.invocations;
		row.has_rate = true;
		row.cache_hit_rate = 0;
	} else {
		row.est_calls = site.est_rows * site.probe.invocations * (1.0 - rate);
		row.has_rate = history;
		row.cache_hit_rate = rate;
	}

	if (site.mcp) {
		row.confidence = "medium";
		return row;
	}

	if (row.est_calls == 0) {
		row.has_prompt = true;
		row.has_completion = true;
		row.has_cost = true;
		row.has_latency = true;
	} else if (stats.usage_rows > 0) {
		row.has_prompt = true;
		row.has_completion = true;
		row.has_cost = true;
		row.est_prompt_tokens = row.est_calls * (stats.prompt / static_cast<double>(stats.usage_rows));
		row.est_completion_tokens = row.est_calls * (stats.completion / static_cast<double>(stats.usage_rows));
		row.est_cost_usd =
		    row.est_calls * (static_cast<double>(stats.cost_nano) / static_cast<double>(stats.usage_rows) / 1e9);
	} else if (site.probe.invocations > 0 && site.probe.prompt_chars > 0) {
		row.has_prompt = true;
		row.est_prompt_tokens = row.est_calls * (site.probe.prompt_chars / site.probe.invocations) / 4.0;
		if (site.arg_source.find("column") != string::npos || site.arg_source.find("expression") != string::npos) {
			AddNote(row.notes, "column text length is unknown");
		}
	}
	if (row.est_calls > 0 && stats.latency_rows > 0) {
		row.has_latency = true;
		row.est_latency_ms = row.est_calls * (stats.latency / static_cast<double>(stats.latency_rows));
	}
	if (!history && !site.probe.cached) {
		AddNote(row.notes, "no ledger rows for this model");
	}

	bool column = site.arg_source.find("column") != string::npos || site.arg_source.find("expression") != string::npos;
	if (site.probe.assumed_half || site.probe.note.find("not estimated") != string::npos ||
	    site.probe.note.find("not found") != string::npos || site.probe.note.find("not constant") != string::npos) {
		row.confidence = "low";
	} else if (site.probe.exact && site.probe.cached && !column) {
		row.confidence = "high";
	} else if (site.probe.exact && history && !column && !site.aggregate) {
		row.confidence = "high";
	} else if (site.probe.exact || history || site.aggregate) {
		row.confidence = "medium";
	} else {
		row.confidence = "low";
	}
	if (!history && !site.probe.cached && !site.probe.exact) {
		row.confidence = "low";
	}
	return row;
}

struct ExplainRows : FunctionData {
	vector<OutRow> rows;
	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<ExplainRows>();
		copy->rows = rows;
		return std::move(copy);
	}
	bool Equals(const FunctionData &) const override {
		return false;
	}
};

struct ExplainState : GlobalTableFunctionState {
	idx_t offset = 0;
};

Value MaybeDouble(bool present, double value) {
	if (!present) {
		return Value(LogicalType::DOUBLE);
	}
	return Value::DOUBLE(value);
}

Value MaybeText(const string &text, bool present) {
	if (!present) {
		return Value(LogicalType::VARCHAR);
	}
	return Value(text);
}

unique_ptr<FunctionData> ExplainBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types,
                                     vector<Identifier> &names) {
	names = {Identifier("node_type"),
	         Identifier("function"),
	         Identifier("model"),
	         Identifier("arg_source"),
	         Identifier("args_preview"),
	         Identifier("est_rows"),
	         Identifier("cache_hit_rate"),
	         Identifier("est_calls"),
	         Identifier("est_prompt_tokens"),
	         Identifier("est_completion_tokens"),
	         Identifier("est_cost_usd"),
	         Identifier("est_latency_ms"),
	         Identifier("confidence"),
	         Identifier("notes")};
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	         LogicalType::VARCHAR, LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	         LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,  LogicalType::DOUBLE,
	         LogicalType::VARCHAR, LogicalType::VARCHAR};
	if (input.inputs.empty() || input.inputs[0].IsNull()) {
		throw InvalidInputException("rvbbit.explain_cost needs a SQL string");
	}
	auto sql = StringValue::Get(input.inputs[0]);
	if (sql.empty()) {
		throw InvalidInputException("rvbbit.explain_cost needs a SQL string");
	}
	auto data = make_uniq<ExplainRows>();
	{
		DepthGuard guard;
		Parser parser(context);
		parser.ParseQuery(sql);
		if (parser.statements.size() != 1) {
			throw InvalidInputException("rvbbit.explain_cost estimates one statement");
		}
		Planner planner(context);
		planner.CreatePlan(std::move(parser.statements[0]));
		if (!planner.plan || !planner.binder) {
			throw InvalidInputException("rvbbit.explain_cost could not plan that statement");
		}
		Optimizer optimizer(*planner.binder, context);
		auto plan = optimizer.Optimize(std::move(planner.plan));
		if (!plan) {
			throw InvalidInputException("rvbbit.explain_cost could not plan that statement");
		}
		PlanWalk walk(context);
		WalkOperator(walk, *plan, optional_idx(), 0);
		for (auto &site : walk.sites) {
			data->rows.push_back(Price(site, walk.StatsFor(site.probe.kind, site.model)));
		}
	}
	OutRow total;
	total.node_type = "TOTAL";
	total.has_rows = true;
	total.confidence = data->rows.empty() ? "high" : "high";
	bool cost_known = true;
	bool prompt_known = true;
	bool completion_known = true;
	bool latency_known = true;
	bool saw_model = false;
	for (auto &row : data->rows) {
		total.est_rows += row.est_rows;
		total.est_calls += row.est_calls;
		total.confidence = Worst(total.confidence, row.confidence);
		if (row.mcp) {
			continue;
		}
		saw_model = true;
		if (!row.has_cost) {
			cost_known = false;
		} else {
			total.est_cost_usd += row.est_cost_usd;
		}
		if (!row.has_prompt) {
			prompt_known = false;
		} else {
			total.est_prompt_tokens += row.est_prompt_tokens;
		}
		if (!row.has_completion) {
			completion_known = false;
		} else {
			total.est_completion_tokens += row.est_completion_tokens;
		}
		if (!row.has_latency) {
			latency_known = false;
		} else {
			total.est_latency_ms += row.est_latency_ms;
		}
	}
	total.has_cost = cost_known;
	total.has_prompt = prompt_known;
	total.has_completion = completion_known;
	total.has_latency = latency_known;
	if (data->rows.empty()) {
		total.has_cost = true;
		total.has_prompt = true;
		total.has_completion = true;
		total.has_latency = true;
		total.notes = "no rvbbit model or MCP calls";
	} else if (!saw_model) {
		total.has_cost = true;
		total.has_prompt = true;
		total.has_completion = true;
		total.has_latency = true;
	}
	data->rows.push_back(std::move(total));
	return std::move(data);
}

unique_ptr<GlobalTableFunctionState> ExplainInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ExplainState>();
}

void ExplainScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &rows = input.bind_data->Cast<ExplainRows>();
	auto &state = input.global_state->Cast<ExplainState>();
	idx_t count = 0;
	while (state.offset < rows.rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = rows.rows[state.offset++];
		output.data[0].SetValue(count, Value(row.node_type));
		output.data[1].SetValue(count, row.function.empty() ? Value(LogicalType::VARCHAR) : Value(row.function));
		output.data[2].SetValue(count, row.model.empty() ? Value(LogicalType::VARCHAR) : Value(row.model));
		output.data[3].SetValue(count, row.arg_source.empty() ? Value(LogicalType::VARCHAR) : Value(row.arg_source));
		output.data[4].SetValue(count, row.args_preview.empty() ? Value(LogicalType::VARCHAR) : Value(row.args_preview));
		output.data[5].SetValue(count, MaybeDouble(row.has_rows, row.est_rows));
		output.data[6].SetValue(count, MaybeDouble(row.has_rate, row.cache_hit_rate));
		output.data[7].SetValue(count, Value::DOUBLE(row.est_calls));
		output.data[8].SetValue(count, MaybeDouble(row.has_prompt, row.est_prompt_tokens));
		output.data[9].SetValue(count, MaybeDouble(row.has_completion, row.est_completion_tokens));
		output.data[10].SetValue(count, MaybeDouble(row.has_cost, row.est_cost_usd));
		output.data[11].SetValue(count, MaybeDouble(row.has_latency, row.est_latency_ms));
		output.data[12].SetValue(count, Value(row.confidence));
		output.data[13].SetValue(count, row.notes.empty() ? Value(LogicalType::VARCHAR) : Value(row.notes));
		count++;
	}
	output.SetCardinalityUnsafe(count);
}

} // namespace

bool ExplainCostActive() {
	return explain_cost_depth > 0;
}

void RegisterExplainCost(ExtensionLoader &loader) {
	TableFunction explain(Identifier("explain_cost"), {LogicalType::VARCHAR}, ExplainScan, ExplainBind, ExplainInit);
	loader.RegisterFunction(explain);
}

} // namespace rvbbit
} // namespace duckdb
