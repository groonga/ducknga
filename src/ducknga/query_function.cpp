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

#include "ducknga/query_function.hpp"

#include "ducknga/groonga_query_context.hpp"

#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {

namespace {

//! The texts in a chunk are indexed into the temporary database of the
//! thread and searched by the query. A blank query matches nothing.
class DuckngaQueryLocalState : public FunctionLocalState {
public:
	DuckngaQueryLocalState(const char *function_name, const DuckngaQueryBindData &info)
	    : blank_query(DuckngaIsBlankQuery(info.query)), query_context(function_name, info.options),
	      ctx(query_context.Context()), text(ctx) {
		if (!blank_query) {
			query_context.ParseQuery(info.query);
		}
	}

	void Match(const Vector &texts, idx_t count, Vector &result) {
		if (blank_query) {
			MatchNothing(texts, count, result);
			return;
		}
		auto table = query_context.Table();
		grn_table_truncate(ctx, table);
		query_context.CheckError("truncate table");
		grn_table_truncate(ctx, query_context.Lexicon());
		query_context.CheckError("truncate lexicon");

		auto index = query_context.Index();
		auto values = texts.Values<string_t>();
		ids.clear();
		for (auto entry : values) {
			auto id = grn_table_add(ctx, table, nullptr, 0, nullptr);
			query_context.CheckError("add record");
			ids.push_back(id);
			if (!entry.IsValid()) {
				continue;
			}
			auto value = entry.GetValue();
			grn_bulk_write_from(ctx, *text, value.GetData(), 0, value.GetSize());
			query_context.CheckError("write value");
			grn_column_index_update(ctx, index, id, 1, nullptr, *text);
			query_context.CheckError("update index");
		}

		grn::UniqueObj result_set(ctx, grn_table_select(ctx, table, query_context.Expression(), nullptr, GRN_OP_OR));
		query_context.CheckError("select");
		auto writer = FlatVector::Writer<bool>(result, count);
		idx_t i = 0;
		for (auto entry : values) {
			if (entry.IsValid()) {
				writer.WriteValue(grn_table_get(ctx, result_set.get(), &ids[i], sizeof(grn_id)) != GRN_ID_NIL);
			} else {
				writer.WriteNull();
			}
			i++;
		}
	}

private:
	void MatchNothing(const Vector &texts, idx_t count, Vector &result) {
		auto writer = FlatVector::Writer<bool>(result, count);
		for (auto entry : texts.Values<string_t>()) {
			if (entry.IsValid()) {
				writer.WriteValue(false);
			} else {
				writer.WriteNull();
			}
		}
	}

	bool blank_query;
	// query_context must be destroyed after text.
	GroongaQueryContext query_context;
	grn_ctx *ctx;
	grn::TextBulk text;
	vector<grn_id> ids;
};

unique_ptr<FunctionData> DuckngaQueryBind(BindScalarFunctionInput &input) {
	return DuckngaBindQuery(input, 1, DUCKNGA_QUERY_FUNCTION_NAME);
}

unique_ptr<FunctionData> DuckngaMatchBind(BindScalarFunctionInput &input) {
	return DuckngaBindQuery(input, 1, DUCKNGA_MATCH_FUNCTION_NAME, true);
}

unique_ptr<FunctionLocalState> DuckngaQueryInitLocalState(ExpressionState &state, const BoundFunctionExpression &expr,
                                                          FunctionData *bind_data) {
	auto &info = bind_data->Cast<DuckngaQueryBindData>();
	if (info.query_is_null) {
		return nullptr;
	}
	auto function_name = expr.Function().GetName().GetIdentifierName() == DUCKNGA_MATCH_FUNCTION_NAME
	                         ? DUCKNGA_MATCH_FUNCTION_NAME
	                         : DUCKNGA_QUERY_FUNCTION_NAME;
	return make_uniq<DuckngaQueryLocalState>(function_name, info);
}

void DuckngaQueryFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	auto &info = func_expr.BindInfo()->Cast<DuckngaQueryBindData>();
	if (info.query_is_null) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
		ConstantVector::SetNull(result, true);
		return;
	}
	auto &local_state = ExecuteFunctionState::GetFunctionState(state)->Cast<DuckngaQueryLocalState>();
	local_state.Match(args.data[0], args.size(), result);
}

//! The options are keyword-only parameters with NULL defaults. NULL
//! means the default. SPECIAL_HANDLING is needed not to return NULL
//! for the NULL defaults. NULL text and query are handled by the
//! function.
ScalarFunction CreateFunction(const char *name, const char *query_name, bind_scalar_function_t bind) {
	return ScalarFunction(Identifier(name),
	                      {FunctionParameter(Identifier("text"), LogicalType::VARCHAR),
	                       FunctionParameter(Identifier(query_name), LogicalType::VARCHAR),
	                       FunctionParameter(Identifier(DUCKNGA_TOKENIZER_OPTION), LogicalType::VARCHAR,
	                                         Value(LogicalType::VARCHAR), FunctionParameterKind::KEYWORD_ONLY),
	                       FunctionParameter(Identifier(DUCKNGA_NORMALIZER_OPTION), LogicalType::VARCHAR,
	                                         Value(LogicalType::VARCHAR), FunctionParameterKind::KEYWORD_ONLY)},
	                      LogicalType::BOOLEAN, DuckngaQueryFunction, bind, nullptr, DuckngaQueryInitLocalState,
	                      LogicalType(LogicalTypeId::INVALID), FunctionStability::CONSISTENT,
	                      FunctionNullHandling::SPECIAL_HANDLING);
}

} // namespace

void RegisterDuckngaQueryFunction(ExtensionLoader &loader) {
	loader.RegisterFunction(CreateFunction(DUCKNGA_QUERY_FUNCTION_NAME, "query", DuckngaQueryBind));
	loader.RegisterFunction(CreateFunction(DUCKNGA_MATCH_FUNCTION_NAME, "keyword", DuckngaMatchBind));
}

} // namespace duckdb
