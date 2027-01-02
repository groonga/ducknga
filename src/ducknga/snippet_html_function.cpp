/*
  Copyright (C) 2026-2027  Sutou Kouhei <kou@clear-code.com>

  This library is free software; you can redistribute it and/or
  modify it under the terms of the GNU Lesser General Public
  License as published by the Free Software Foundation; either
  version 2.1 of the License, or (at your option) any later version.

  This library is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
  Lesser General Public License for more details.

  You should have received a copy of the GNU Lesser General Public
  License along with this library; if not, write to the Free Software
  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
*/

#include "ducknga/snippet_html_function.hpp"

#include "ducknga/groonga_query_context.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <cstring>

namespace duckdb {

namespace {

constexpr const char *FUNCTION_NAME = "ducknga_snippet_html";

// The same as Groonga's snippet_html().
constexpr uint32_t DEFAULT_WIDTH = 200;
constexpr uint32_t DEFAULT_MAX_N_RESULTS = 3;
constexpr const char *WIDTH_OPTION = "width";
constexpr const char *MAX_N_RESULTS_OPTION = "max_n_results";
// Groonga's snippet_html() uses <span class="keyword">. We use <mark>
// because it's the standard HTML element for highlighting search
// keywords: it's highlighted without CSS and HTML sanitizers keep it.
constexpr const char *OPEN_TAG = "<mark>";
constexpr const char *CLOSE_TAG = "</mark>";
// Groonga's flags and mappings are C macros.
// NOLINTBEGIN(bugprone-signed-bitwise,hicpp-signed-bitwise,cppcoreguidelines-pro-type-cstyle-cast,cppcoreguidelines-avoid-non-const-global-variables)
constexpr int FLAGS = GRN_SNIP_SKIP_LEADING_SPACES;
grn_snip_mapping *const MAPPING = GRN_SNIP_MAPPING_HTML_ESCAPE;
// NOLINTEND(bugprone-signed-bitwise,hicpp-signed-bitwise,cppcoreguidelines-pro-type-cstyle-cast,cppcoreguidelines-avoid-non-const-global-variables)

struct DuckngaSnippetHTMLBindData : public DuckngaQueryBindData {
	DuckngaSnippetHTMLBindData(const DuckngaQueryBindData &query_data, uint32_t width_p, uint32_t max_n_results_p)
	    : DuckngaQueryBindData(query_data.query_is_null, query_data.query, query_data.options,
	                           query_data.options_are_specified),
	      width(width_p), max_n_results(max_n_results_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<DuckngaSnippetHTMLBindData>(*this, width, max_n_results);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<DuckngaSnippetHTMLBindData>();
		return DuckngaQueryBindData::Equals(other_p) && width == other.width && max_n_results == other.max_n_results;
	}

	uint32_t width;
	uint32_t max_n_results;
};

//! The snippet is made from the keywords in the query. It doesn't use
//! any index. A blank query has no keywords.
class DuckngaSnippetHTMLLocalState : public FunctionLocalState {
public:
	explicit DuckngaSnippetHTMLLocalState(const DuckngaSnippetHTMLBindData &info)
	    : blank_query(DuckngaIsBlankQuery(info.query)), query_context(FUNCTION_NAME, info.options),
	      ctx(query_context.Context()), snip(ctx, nullptr) {
		if (blank_query) {
			return;
		}
		query_context.ParseQuery(info.query);
		snip.reset(grn_snip_open(ctx, FLAGS, info.width, info.max_n_results, OPEN_TAG,
		                         static_cast<unsigned int>(strlen(OPEN_TAG)), CLOSE_TAG,
		                         static_cast<unsigned int>(strlen(CLOSE_TAG)), MAPPING));
		query_context.CheckError("open snippet");
		// The normalizer must be set before keywords are added because
		// keywords are normalized when they are added.
		grn::TextBulk normalizers(ctx);
		auto normalizer = info.options.GetNormalizer();
		grn_bulk_write(ctx, *normalizers, normalizer, strlen(normalizer));
		query_context.CheckError("write snippet normalizer");
		grn_snip_set_normalizers(ctx, snip.get(), *normalizers);
		query_context.CheckError("set snippet normalizer");
		grn_expr_snip_add_conditions(ctx, query_context.Expression(), snip.get(), 0, nullptr, nullptr, nullptr,
		                             nullptr);
		query_context.CheckError("add snippet conditions");
	}

	void Snippet(const Vector &texts, idx_t count, Vector &result) {
		auto values = texts.Values<string_t>();
		auto writer = FlatVector::Writer<VectorListType<string_t>>(result, count);
		for (auto entry : values) {
			if (!entry.IsValid()) {
				writer.WriteNull();
				continue;
			}
			if (blank_query) {
				writer.WriteList(0);
				continue;
			}
			auto value = entry.GetValue();
			unsigned int n_results = 0;
			unsigned int max_tagged_length = 0;
			auto rc = grn_snip_exec(ctx, snip.get(), value.GetData(), static_cast<unsigned int>(value.GetSize()),
			                        &n_results, &max_tagged_length);
			query_context.CheckError(rc, "make snippet");
			buffer.resize(max_tagged_length);
			unsigned int i = 0;
			for (auto &child_writer : writer.WriteList(n_results)) {
				unsigned int length = 0;
				rc = grn_snip_get_result(ctx, snip.get(), i, buffer.data(), &length);
				query_context.CheckError(rc, "get snippet");
				child_writer.WriteValue(string_t(buffer.data(), length));
				i++;
			}
		}
	}

private:
	bool blank_query;
	// query_context must be destroyed after snip.
	GroongaQueryContext query_context;
	grn_ctx *ctx;
	grn::UniqueObj snip;
	vector<char> buffer;
};

uint32_t BindPositiveOption(BindScalarFunctionInput &input, const char *name) {
	auto value = input.TryGetConstant(Identifier(name));
	if (!value || value->IsNull()) {
		throw BinderException("%s: %s must be a non-NULL constant", FUNCTION_NAME, name);
	}
	auto number = value->GetValue<uint32_t>();
	if (number == 0) {
		throw BinderException("%s: %s must be positive", FUNCTION_NAME, name);
	}
	return number;
}

unique_ptr<FunctionData> DuckngaSnippetHTMLBind(BindScalarFunctionInput &input) {
	auto query_data = DuckngaBindQuery(input, 1, FUNCTION_NAME);
	auto width = BindPositiveOption(input, WIDTH_OPTION);
	auto max_n_results = BindPositiveOption(input, MAX_N_RESULTS_OPTION);
	return make_uniq<DuckngaSnippetHTMLBindData>(*query_data, width, max_n_results);
}

unique_ptr<FunctionLocalState> DuckngaSnippetHTMLInitLocalState(ExpressionState &state,
                                                                const BoundFunctionExpression &expr,
                                                                optional_ptr<const FunctionData> bind_data) {
	auto &info = bind_data->Cast<DuckngaSnippetHTMLBindData>();
	if (info.query_is_null) {
		return nullptr;
	}
	return make_uniq<DuckngaSnippetHTMLLocalState>(info);
}

void DuckngaSnippetHTMLFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	auto &info = func_expr.BindInfo()->Cast<DuckngaQueryBindData>();
	if (info.query_is_null) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
		ConstantVector::SetNull(result, true);
		return;
	}
	auto &local_state = ExecuteFunctionState::GetFunctionState(state)->Cast<DuckngaSnippetHTMLLocalState>();
	local_state.Snippet(args.data[0], args.size(), result);
}

} // namespace

void RegisterDuckngaSnippetHTMLFunction(ExtensionLoader &loader) {
	loader.RegisterFunction(
	    ScalarFunction(Identifier(FUNCTION_NAME),
	                   {FunctionParameter(Identifier("text"), LogicalType::VARCHAR),
	                    FunctionParameter(Identifier("query"), LogicalType::VARCHAR),
	                    FunctionParameter(Identifier(DUCKNGA_NORMALIZER_OPTION), LogicalType::VARCHAR,
	                                      Value(LogicalType::VARCHAR), FunctionParameterKind::KEYWORD_ONLY),
	                    FunctionParameter(Identifier(WIDTH_OPTION), LogicalType::UINTEGER,
	                                      Value::UINTEGER(DEFAULT_WIDTH), FunctionParameterKind::KEYWORD_ONLY),
	                    FunctionParameter(Identifier(MAX_N_RESULTS_OPTION), LogicalType::UINTEGER,
	                                      Value::UINTEGER(DEFAULT_MAX_N_RESULTS), FunctionParameterKind::KEYWORD_ONLY)},
	                   LogicalType::LIST(LogicalType::VARCHAR), DuckngaSnippetHTMLFunction, DuckngaSnippetHTMLBind,
	                   nullptr, DuckngaSnippetHTMLInitLocalState, LogicalType(LogicalTypeId::INVALID),
	                   FunctionStability::CONSISTENT, FunctionNullHandling::SPECIAL_HANDLING));
}

} // namespace duckdb
