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

#include "duckdb/planner/expression.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"

#include <cstring>

namespace duckdb {

namespace {

// Groonga's flags are signed int macros.
// NOLINTBEGIN(bugprone-signed-bitwise,hicpp-signed-bitwise)
constexpr grn_table_flags TABLE_FLAGS = GRN_OBJ_TABLE_NO_KEY;
constexpr grn_table_flags LEXICON_FLAGS = GRN_OBJ_TABLE_PAT_KEY;
constexpr grn_column_flags INDEX_FLAGS = GRN_OBJ_COLUMN_INDEX | GRN_OBJ_WITH_POSITION;
constexpr grn_expr_flags QUERY_FLAGS = GRN_EXPR_SYNTAX_QUERY | GRN_EXPR_ALLOW_PRAGMA;
// NOLINTEND(bugprone-signed-bitwise,hicpp-signed-bitwise)

//! Returns the string option or an empty string if it's NULL. specified
//! is set to true if it's not NULL.
string BindStringOption(BindScalarFunctionInput &input, const char *name, const char *function_name, bool &specified) {
	auto value = input.TryGetConstant(Identifier(name));
	if (!value) {
		throw BinderException("%s: %s must be a constant", function_name, name);
	}
	if (value->IsNull()) {
		return string();
	}
	specified = true;
	return StringValue::Get(*value);
}

} // namespace

grn::UniqueObj DuckngaParseQuery(grn_ctx *ctx, grn_obj *table, grn_obj *index, const string &query, const string &tag) {
	auto check_error = [&](const char *action) {
		if (ctx->rc != GRN_SUCCESS) {
			throw IOException("%s: failed to %s: %s", tag, action, ctx->errbuf);
		}
	};
	grn::UniqueObj expr(ctx, grn_expr_create(ctx, nullptr, 0));
	check_error("create expression");
	auto record = grn_expr_add_var(ctx, expr.get(), nullptr, 0);
	check_error("add expression variable");
	grn_obj_reinit(ctx, record, grn_obj_id(ctx, table), 0);
	check_error("initialize expression variable");
	grn_expr_parse(ctx, expr.get(), query.c_str(), static_cast<unsigned int>(query.size()), index, GRN_OP_MATCH,
	               GRN_OP_AND, QUERY_FLAGS);
	if (ctx->rc != GRN_SUCCESS) {
		throw InvalidInputException("%s: invalid query: <%s>: %s", tag, query, ctx->errbuf);
	}
	return expr;
}

GroongaContext DuckngaOpenGroongaContext(const char *tag) {
	GroongaContext ctx(grn_ctx_open(0));
	if (!ctx) {
		throw IOException("%s: failed to open Groonga context", tag);
	}
	return ctx;
}

DuckngaQueryBindData::DuckngaQueryBindData(bool query_is_null_p, string query_p, DuckngaTextOptions options_p,
                                           bool options_are_specified_p)
    : query_is_null(query_is_null_p), query(std::move(query_p)), options(std::move(options_p)),
      options_are_specified(options_are_specified_p) {
}

unique_ptr<FunctionData> DuckngaQueryBindData::Copy() const {
	return make_uniq<DuckngaQueryBindData>(query_is_null, query, options, options_are_specified);
}

bool DuckngaQueryBindData::Equals(const FunctionData &other_p) const {
	auto &other = other_p.Cast<DuckngaQueryBindData>();
	return query_is_null == other.query_is_null && query == other.query && options == other.options &&
	       options_are_specified == other.options_are_specified;
}

unique_ptr<DuckngaQueryBindData> DuckngaBindQuery(BindScalarFunctionInput &input, idx_t index,
                                                  const char *function_name, bool keyword) {
	// A prepared statement parameter is bound again with its value.
	if (input.GetArguments()[index]->HasParameter()) {
		throw ParameterNotResolvedException();
	}
	auto query = input.TryGetConstant(index);
	if (!query) {
		throw BinderException("%s: query must be a constant", function_name);
	}
	DuckngaTextOptions options;
	bool options_are_specified = false;
	for (auto &argument_name : input.GetBoundFunction().GetNamedArguments()) {
		if (argument_name == Identifier(DUCKNGA_TOKENIZER_OPTION)) {
			options.tokenizer = BindStringOption(input, DUCKNGA_TOKENIZER_OPTION, function_name, options_are_specified);
		} else if (argument_name == Identifier(DUCKNGA_NORMALIZER_OPTION)) {
			options.normalizer =
			    BindStringOption(input, DUCKNGA_NORMALIZER_OPTION, function_name, options_are_specified);
		}
	}
	if (query->IsNull()) {
		return make_uniq<DuckngaQueryBindData>(true, string(), std::move(options), options_are_specified);
	}
	auto query_string = StringValue::Get(*query);
	if (keyword) {
		query_string = DuckngaKeywordToQuery(query_string);
	}
	return make_uniq<DuckngaQueryBindData>(false, std::move(query_string), std::move(options), options_are_specified);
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

GroongaQueryContext::GroongaQueryContext(const char *function_name_p, const DuckngaTextOptions &options)
    : function_name(function_name_p), ctx_owner(DuckngaOpenGroongaContext(function_name_p)), ctx(ctx_owner.get()),
      db(ctx, nullptr), expr(ctx, nullptr) {
	ctx->encoding = GRN_ENC_UTF8;
	db.reset(grn_db_create(ctx, nullptr, nullptr));
	CheckError("create database");
	table = grn_table_create(ctx, nullptr, 0, nullptr, TABLE_FLAGS, nullptr, nullptr);
	CheckError("create table");
	lexicon = grn_table_create(ctx, nullptr, 0, nullptr, LEXICON_FLAGS, grn_ctx_at(ctx, GRN_DB_SHORT_TEXT), nullptr);
	CheckError("create lexicon");
	SetModule(lexicon, GRN_INFO_DEFAULT_TOKENIZER, options.GetTokenizer());
	SetModule(lexicon, GRN_INFO_NORMALIZER, options.GetNormalizer());
	index = grn_column_create(ctx, lexicon, "index", 5, nullptr, INDEX_FLAGS, table);
	CheckError("create index");
}

void GroongaQueryContext::ParseQuery(const string &query) {
	expr = DuckngaParseQuery(ctx, table, index, query, function_name);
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

GroongaScoreReader::GroongaScoreReader(grn_ctx *ctx_p, grn_obj *result_set, const string &tag)
    : ctx(ctx_p), accessor(ctx, grn_obj_column(ctx, result_set, GRN_COLUMN_NAME_SCORE, GRN_COLUMN_NAME_SCORE_LEN)) {
	if (ctx->rc != GRN_SUCCESS) {
		throw IOException("%s: failed to get score accessor: %s", tag, ctx->errbuf);
	}
	// NOLINTNEXTLINE(bugprone-signed-bitwise,hicpp-signed-bitwise)
	GRN_FLOAT_INIT(&value, 0);
}

GroongaScoreReader::~GroongaScoreReader() {
	GRN_OBJ_FIN(ctx, &value);
}

double GroongaScoreReader::Read(grn_id result_id) {
	// NOLINTBEGIN(bugprone-signed-bitwise,hicpp-signed-bitwise,cppcoreguidelines-pro-type-cstyle-cast)
	GRN_BULK_REWIND(&value);
	grn_obj_get_value(ctx, accessor.get(), result_id, &value);
	return GRN_FLOAT_VALUE(&value);
	// NOLINTEND(bugprone-signed-bitwise,hicpp-signed-bitwise,cppcoreguidelines-pro-type-cstyle-cast)
}

GroongaChunkMatcher::GroongaChunkMatcher(const char *function_name, const string &query,
                                         const DuckngaTextOptions &options)
    : blank_query(DuckngaIsBlankQuery(query)), query_context(function_name, options), ctx(query_context.Context()),
      text(ctx), result_set(ctx, nullptr) {
	if (!blank_query) {
		query_context.ParseQuery(query);
	}
}

grn_obj *GroongaChunkMatcher::Search(const Vector &texts) {
	result_set.reset();
	if (blank_query) {
		return nullptr;
	}
	auto table = query_context.Table();
	grn_table_truncate(ctx, table);
	query_context.CheckError("truncate table");
	grn_table_truncate(ctx, query_context.Lexicon());
	query_context.CheckError("truncate lexicon");

	auto index = query_context.Index();
	ids.clear();
	for (auto entry : texts.Values<string_t>()) {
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

	result_set.reset(grn_table_select(ctx, table, query_context.Expression(), nullptr, GRN_OP_OR));
	query_context.CheckError("select");
	return result_set.get();
}

idx_t GroongaChunkMatcher::Match(const Vector &texts, idx_t count, SelectionVector &selection, vector<double> *scores) {
	if (scores) {
		scores->clear();
	}
	auto result = Search(texts);
	if (!result) {
		return 0;
	}
	unique_ptr<GroongaScoreReader> score_reader;
	if (scores) {
		score_reader = make_uniq<GroongaScoreReader>(ctx, result, query_context.FunctionName());
	}
	idx_t n_matched = 0;
	for (idx_t i = 0; i < count; i++) {
		auto result_id = grn_table_get(ctx, result, &ids[i], sizeof(grn_id));
		if (result_id == GRN_ID_NIL) {
			continue;
		}
		selection.set_index(n_matched++, i);
		if (score_reader) {
			scores->push_back(score_reader->Read(result_id));
		}
	}
	return n_matched;
}

void GroongaChunkMatcher::MatchBoolean(const Vector &texts, idx_t count, Vector &result) {
	auto matched = Search(texts);
	auto writer = FlatVector::Writer<bool>(result, count);
	idx_t i = 0;
	for (auto entry : texts.Values<string_t>()) {
		if (!entry.IsValid()) {
			writer.WriteNull();
		} else if (!matched) {
			writer.WriteValue(false);
		} else {
			writer.WriteValue(grn_table_get(ctx, matched, &ids[i], sizeof(grn_id)) != GRN_ID_NIL);
		}
		i++;
	}
}

} // namespace duckdb
