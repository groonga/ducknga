/*
  Copyright (C) 2026  Sutou Kouhei <kou@clear-code.com>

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

#include "duckdb/common/exception.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

#include <groonga.hpp>

#include <cstring>
#include <memory>

namespace duckdb {

namespace {

constexpr const char *DEFAULT_TOKENIZER = "TokenNgram";
constexpr const char *DEFAULT_NORMALIZER = "NormalizerNFKC(\"version\", \"17.0.0\")";

// Groonga's flags are signed int macros.
// NOLINTBEGIN(bugprone-signed-bitwise,hicpp-signed-bitwise)
constexpr grn_table_flags DOCS_FLAGS = GRN_OBJ_TABLE_NO_KEY;
constexpr grn_table_flags TERMS_FLAGS = GRN_OBJ_TABLE_PAT_KEY;
constexpr grn_column_flags INDEX_FLAGS = GRN_OBJ_COLUMN_INDEX | GRN_OBJ_WITH_POSITION;
constexpr grn_expr_flags QUERY_FLAGS = GRN_EXPR_SYNTAX_QUERY | GRN_EXPR_ALLOW_PRAGMA;
// NOLINTEND(bugprone-signed-bitwise,hicpp-signed-bitwise)

struct GroongaContextCloser {
	void operator()(grn_ctx *ctx) const {
		grn_ctx_close(ctx);
	}
};
using GroongaContext = std::unique_ptr<grn_ctx, GroongaContextCloser>;

GroongaContext OpenGroongaContext() {
	GroongaContext ctx(grn_ctx_open(0));
	if (!ctx) {
		throw IOException("ducknga_query: failed to open Groonga context");
	}
	return ctx;
}

struct DuckngaQueryBindData : public FunctionData {
	DuckngaQueryBindData(bool query_is_null_p, string query_p)
	    : query_is_null(query_is_null_p), query(std::move(query_p)) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<DuckngaQueryBindData>(query_is_null, query);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<DuckngaQueryBindData>();
		return query_is_null == other.query_is_null && query == other.query;
	}

	bool query_is_null;
	string query;
};

//! Each thread has its own Groonga context and temporary database. The
//! texts in a chunk are indexed in the database and searched by the query.
class DuckngaQueryLocalState : public FunctionLocalState {
public:
	DuckngaQueryLocalState()
	    : ctx_owner(OpenGroongaContext()), ctx(ctx_owner.get()), db(ctx, nullptr), text(ctx), expr(ctx, nullptr) {
	}

	void Open(const string &query) {
		ctx->encoding = GRN_ENC_UTF8;
		db.reset(grn_db_create(ctx, nullptr, nullptr));
		CheckError("create database");
		docs = grn_table_create(ctx, nullptr, 0, nullptr, DOCS_FLAGS, nullptr, nullptr);
		CheckError("create table");
		terms = grn_table_create(ctx, nullptr, 0, nullptr, TERMS_FLAGS, grn_ctx_at(ctx, GRN_DB_SHORT_TEXT), nullptr);
		CheckError("create lexicon");
		SetModule(terms, GRN_INFO_DEFAULT_TOKENIZER, DEFAULT_TOKENIZER);
		SetModule(terms, GRN_INFO_NORMALIZER, DEFAULT_NORMALIZER);
		index = grn_column_create(ctx, terms, "index", 5, nullptr, INDEX_FLAGS, docs);
		CheckError("create index");

		expr.reset(grn_expr_create(ctx, nullptr, 0));
		CheckError("create expression");
		auto record = grn_expr_add_var(ctx, expr.get(), nullptr, 0);
		CheckError("add expression variable");
		grn_obj_reinit(ctx, record, grn_obj_id(ctx, docs), 0);
		CheckError("initialize expression variable");
		grn_expr_parse(ctx, expr.get(), query.c_str(), static_cast<unsigned int>(query.size()), index, GRN_OP_MATCH,
		               GRN_OP_AND, QUERY_FLAGS);
		if (ctx->rc != GRN_SUCCESS) {
			throw InvalidInputException("ducknga_query: invalid query: <%s>: %s", query, ctx->errbuf);
		}
	}

	void Match(const Vector &texts, idx_t count, Vector &result) {
		grn_table_truncate(ctx, docs);
		CheckError("truncate table");
		grn_table_truncate(ctx, terms);
		CheckError("truncate lexicon");

		auto values = texts.Values<string_t>();
		ids.clear();
		for (auto entry : values) {
			auto id = grn_table_add(ctx, docs, nullptr, 0, nullptr);
			CheckError("add record");
			ids.push_back(id);
			if (!entry.IsValid()) {
				continue;
			}
			auto value = entry.GetValue();
			grn_bulk_write_from(ctx, *text, value.GetData(), 0, value.GetSize());
			CheckError("write value");
			grn_column_index_update(ctx, index, id, 1, nullptr, *text);
			CheckError("update index");
		}

		grn::UniqueObj result_set(ctx, grn_table_select(ctx, docs, expr.get(), nullptr, GRN_OP_OR));
		CheckError("select");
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
	//! Each Groonga API call resets the error. So this must be called just after the call.
	void CheckError(const char *tag) {
		if (ctx->rc != GRN_SUCCESS) {
			throw IOException("ducknga_query: failed to %s: %s", tag, ctx->errbuf);
		}
	}

	void SetModule(grn_obj *table, grn_info_type type, const char *module) {
		grn::TextBulk value(ctx);
		grn_bulk_write(ctx, *value, module, strlen(module));
		CheckError("write lexicon module");
		grn_obj_set_info(ctx, table, type, *value);
		CheckError("set lexicon module");
	}

	// Members are destroyed in reverse order: the expression and the
	// buffer, then the database with its temporary objects, then the
	// context.
	GroongaContext ctx_owner;
	grn_ctx *ctx;
	grn::UniqueObj db;
	grn_obj *docs = nullptr;
	grn_obj *index = nullptr;
	grn_obj *terms = nullptr;
	grn::TextBulk text;
	grn::UniqueObj expr;
	vector<grn_id> ids;
};

unique_ptr<FunctionData> DuckngaQueryBind(BindScalarFunctionInput &input) {
	auto query = input.TryGetConstant(1);
	if (!query) {
		throw BinderException("ducknga_query: query must be a constant");
	}
	if (query->IsNull()) {
		return make_uniq<DuckngaQueryBindData>(true, string());
	}
	return make_uniq<DuckngaQueryBindData>(false, StringValue::Get(*query));
}

unique_ptr<FunctionLocalState> DuckngaQueryInitLocalState(ExpressionState &state, const BoundFunctionExpression &expr,
                                                          FunctionData *bind_data) {
	auto &info = bind_data->Cast<DuckngaQueryBindData>();
	if (info.query_is_null) {
		return nullptr;
	}
	auto local_state = make_uniq<DuckngaQueryLocalState>();
	local_state->Open(info.query);
	return std::move(local_state);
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

} // namespace

void RegisterDuckngaQueryFunction(ExtensionLoader &loader) {
	loader.RegisterFunction(ScalarFunction("ducknga_query", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                       LogicalType::BOOLEAN, DuckngaQueryFunction, DuckngaQueryBind, nullptr,
	                                       DuckngaQueryInitLocalState));
}

} // namespace duckdb
