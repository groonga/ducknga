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

#include "ducknga/groonga_query_context.hpp"

#include "duckdb/common/exception.hpp"

#include <cstring>

namespace duckdb {

namespace {

constexpr const char *DEFAULT_TOKENIZER = "TokenNgram";

// Groonga's flags are signed int macros.
// NOLINTBEGIN(bugprone-signed-bitwise,hicpp-signed-bitwise)
constexpr grn_table_flags TABLE_FLAGS = GRN_OBJ_TABLE_NO_KEY;
constexpr grn_table_flags LEXICON_FLAGS = GRN_OBJ_TABLE_PAT_KEY;
constexpr grn_column_flags INDEX_FLAGS = GRN_OBJ_COLUMN_INDEX | GRN_OBJ_WITH_POSITION;
constexpr grn_expr_flags QUERY_FLAGS = GRN_EXPR_SYNTAX_QUERY | GRN_EXPR_ALLOW_PRAGMA;
// NOLINTEND(bugprone-signed-bitwise,hicpp-signed-bitwise)

GroongaContext OpenGroongaContext(const char *function_name) {
	GroongaContext ctx(grn_ctx_open(0));
	if (!ctx) {
		throw IOException("%s: failed to open Groonga context", function_name);
	}
	return ctx;
}

} // namespace

DuckngaQueryBindData::DuckngaQueryBindData(bool query_is_null_p, string query_p)
    : query_is_null(query_is_null_p), query(std::move(query_p)) {
}

unique_ptr<FunctionData> DuckngaQueryBindData::Copy() const {
	return make_uniq<DuckngaQueryBindData>(query_is_null, query);
}

bool DuckngaQueryBindData::Equals(const FunctionData &other_p) const {
	auto &other = other_p.Cast<DuckngaQueryBindData>();
	return query_is_null == other.query_is_null && query == other.query;
}

unique_ptr<FunctionData> DuckngaBindConstantQuery(BindScalarFunctionInput &input, idx_t index,
                                                  const char *function_name, bool keyword) {
	// A prepared statement parameter is bound again with its value.
	if (input.GetArguments()[index]->HasParameter()) {
		throw ParameterNotResolvedException();
	}
	auto query = input.TryGetConstant(index);
	if (!query) {
		throw BinderException("%s: query must be a constant", function_name);
	}
	if (query->IsNull()) {
		return make_uniq<DuckngaQueryBindData>(true, string());
	}
	auto query_string = StringValue::Get(*query);
	if (keyword) {
		query_string = DuckngaKeywordToQuery(query_string);
	}
	return make_uniq<DuckngaQueryBindData>(false, std::move(query_string));
}

string DuckngaKeywordToQuery(const string &keyword) {
	if (DuckngaIsBlankQuery(keyword)) {
		return string();
	}
	string query = "\"";
	for (auto c : keyword) {
		if (c == '"' || c == '\\') {
			query += '\\';
		}
		query += c;
	}
	query += '"';
	return query;
}

bool DuckngaIsBlankQuery(const string &query) {
	// Groonga's query syntax treats ASCII spaces and U+3000 (ideographic
	// space) as separators.
	static const string IDEOGRAPHIC_SPACE = "\xe3\x80\x80";
	idx_t i = 0;
	while (i < query.size()) {
		auto c = query[i];
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
			i++;
		} else if (query.compare(i, IDEOGRAPHIC_SPACE.size(), IDEOGRAPHIC_SPACE) == 0) {
			i += IDEOGRAPHIC_SPACE.size();
		} else {
			return false;
		}
	}
	return true;
}

GroongaQueryContext::GroongaQueryContext(const char *function_name_p)
    : function_name(function_name_p), ctx_owner(OpenGroongaContext(function_name_p)), ctx(ctx_owner.get()),
      db(ctx, nullptr), expr(ctx, nullptr) {
	ctx->encoding = GRN_ENC_UTF8;
	db.reset(grn_db_create(ctx, nullptr, nullptr));
	CheckError("create database");
	table = grn_table_create(ctx, nullptr, 0, nullptr, TABLE_FLAGS, nullptr, nullptr);
	CheckError("create table");
	lexicon = grn_table_create(ctx, nullptr, 0, nullptr, LEXICON_FLAGS, grn_ctx_at(ctx, GRN_DB_SHORT_TEXT), nullptr);
	CheckError("create lexicon");
	SetModule(lexicon, GRN_INFO_DEFAULT_TOKENIZER, DEFAULT_TOKENIZER);
	SetModule(lexicon, GRN_INFO_NORMALIZER, DUCKNGA_DEFAULT_NORMALIZER);
	index = grn_column_create(ctx, lexicon, "index", 5, nullptr, INDEX_FLAGS, table);
	CheckError("create index");
}

void GroongaQueryContext::ParseQuery(const string &query) {
	expr.reset(grn_expr_create(ctx, nullptr, 0));
	CheckError("create expression");
	auto record = grn_expr_add_var(ctx, expr.get(), nullptr, 0);
	CheckError("add expression variable");
	grn_obj_reinit(ctx, record, grn_obj_id(ctx, table), 0);
	CheckError("initialize expression variable");
	grn_expr_parse(ctx, expr.get(), query.c_str(), static_cast<unsigned int>(query.size()), index, GRN_OP_MATCH,
	               GRN_OP_AND, QUERY_FLAGS);
	if (ctx->rc != GRN_SUCCESS) {
		throw InvalidInputException("%s: invalid query: <%s>: %s", function_name, query, ctx->errbuf);
	}
}

void GroongaQueryContext::CheckError(const char *tag) const {
	if (ctx->rc != GRN_SUCCESS) {
		throw IOException("%s: failed to %s: %s", function_name, tag, ctx->errbuf);
	}
}

void GroongaQueryContext::CheckError(grn_rc rc, const char *tag) const {
	CheckError(tag);
	if (rc != GRN_SUCCESS) {
		throw IOException("%s: failed to %s: %s", function_name, tag, grn_rc_to_string(rc));
	}
}

void GroongaQueryContext::SetModule(grn_obj *target, grn_info_type type, const char *module) {
	grn::TextBulk value(ctx);
	grn_bulk_write(ctx, *value, module, strlen(module));
	CheckError("write lexicon module");
	grn_obj_set_info(ctx, target, type, *value);
	CheckError("set lexicon module");
}

} // namespace duckdb
