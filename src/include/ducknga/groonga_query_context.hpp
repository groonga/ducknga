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

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/function/scalar_function.hpp"

#include <groonga.hpp>

#include <memory>

namespace duckdb {

constexpr const char *DUCKNGA_DEFAULT_TOKENIZER = "TokenNgram";
constexpr const char *DUCKNGA_DEFAULT_NORMALIZER = "NormalizerNFKC(\"version\", \"17.0.0\")";
//! The names of the options. They are the same as the options of
//! CREATE INDEX ... USING DUCKNGA WITH (...).
constexpr const char *DUCKNGA_TOKENIZER_OPTION = "tokenizer";
constexpr const char *DUCKNGA_NORMALIZER_OPTION = "normalizer";

//! How texts are tokenized and normalized. An empty value means the
//! default.
struct DuckngaTextOptions {
	string tokenizer;
	string normalizer;

	const char *GetTokenizer() const {
		return tokenizer.empty() ? DUCKNGA_DEFAULT_TOKENIZER : tokenizer.c_str();
	}
	const char *GetNormalizer() const {
		return normalizer.empty() ? DUCKNGA_DEFAULT_NORMALIZER : normalizer.c_str();
	}
	bool operator==(const DuckngaTextOptions &other) const {
		return tokenizer == other.tokenizer && normalizer == other.normalizer;
	}
	bool operator!=(const DuckngaTextOptions &other) const {
		return !(*this == other);
	}
};

//! The bind data of a function that takes a query as a constant.
struct DuckngaQueryBindData : public FunctionData {
	DuckngaQueryBindData(bool query_is_null_p, string query_p, DuckngaTextOptions options_p,
	                     bool options_are_specified_p);

	unique_ptr<FunctionData> Copy() const override;
	bool Equals(const FunctionData &other_p) const override;

	bool query_is_null;
	//! A query in Groonga's query syntax. A keyword is converted to a
	//! query.
	string query;
	DuckngaTextOptions options;
	//! Whether options are specified by the caller. If not, the options
	//! of the DUCKNGA index for the text column are used.
	bool options_are_specified;
};

//! Binds the query argument at index and the tokenizer and normalizer
//! options if the function has them. They must be constants. A
//! prepared statement parameter is bound again with its value. If
//! keyword is true, the argument is a keyword and it's converted to a
//! query.
unique_ptr<DuckngaQueryBindData> DuckngaBindQuery(BindScalarFunctionInput &input, idx_t index,
                                                  const char *function_name, bool keyword = false);

//! Converts a keyword to a phrase query. Query syntax in keyword isn't
//! used.
string DuckngaKeywordToQuery(const string &keyword);

//! Whether query has only white spaces. Groonga's query syntax rejects
//! it. A blank query matches nothing.
bool DuckngaIsBlankQuery(const string &query);

//! Parses query in Groonga's query syntax for the records in table.
//! index is the default column. tag is the prefix of error messages.
grn::UniqueObj DuckngaParseQuery(grn_ctx *ctx, grn_obj *table, grn_obj *index, const string &query, const string &tag);

struct GroongaContextCloser {
	void operator()(grn_ctx *ctx) const {
		grn_ctx_close(ctx);
	}
};
using GroongaContext = std::unique_ptr<grn_ctx, GroongaContextCloser>;

//! Opens a Groonga context. tag is used in the error message.
GroongaContext DuckngaOpenGroongaContext(const char *tag);

//! A Groonga context with a temporary database that has a table, a
//! lexicon and an index column for the table. Texts aren't stored:
//! they are indexed by the index column directly. A query is parsed
//! with the index column as the default column.
//!
//! A context must be used by only one thread at a time. So each
//! thread has its own GroongaQueryContext.
class GroongaQueryContext {
public:
	explicit GroongaQueryContext(const char *function_name, const DuckngaTextOptions &options = DuckngaTextOptions());

	//! Parses query in Groonga's query syntax.
	void ParseQuery(const string &query);

	//! Each Groonga API call resets the error. So this must be called
	//! just after the call.
	void CheckError(const char *tag) const;
	//! Checks rc returned by a Groonga API too. Some APIs return an error
	//! without setting it to the context.
	void CheckError(grn_rc rc, const char *tag) const;

	grn_ctx *Context() const {
		return ctx;
	}
	grn_obj *Table() const {
		return table;
	}
	grn_obj *Lexicon() const {
		return lexicon;
	}
	grn_obj *Index() const {
		return index;
	}
	grn_obj *Expression() const {
		return expr.get();
	}
	const char *FunctionName() const {
		return function_name;
	}

private:
	void SetModule(grn_obj *target, grn_info_type type, const char *module);

	const char *function_name;
	// Members are destroyed in reverse order: the expression, then the
	// database with its temporary objects, then the context.
	GroongaContext ctx_owner;
	grn_ctx *ctx;
	grn::UniqueObj db;
	grn_obj *table = nullptr;
	grn_obj *lexicon = nullptr;
	grn_obj *index = nullptr;
	grn::UniqueObj expr;
};

//! Reads the scores of the records in a search result.
class GroongaScoreReader {
public:
	//! tag is the prefix of error messages.
	GroongaScoreReader(grn_ctx *ctx, grn_obj *result_set, const string &tag);
	~GroongaScoreReader();
	GroongaScoreReader(const GroongaScoreReader &) = delete;
	GroongaScoreReader &operator=(const GroongaScoreReader &) = delete;

	double Read(grn_id result_id);
	grn_obj *Accessor() const {
		return accessor.get();
	}

private:
	grn_ctx *ctx;
	grn::UniqueObj accessor;
	grn_obj value;
};

//! Matches the texts in a chunk with a query: they are indexed into a
//! temporary index and searched. A blank query matches nothing.
class GroongaChunkMatcher {
public:
	GroongaChunkMatcher(const char *function_name, const string &query, const DuckngaTextOptions &options);

	//! Sets the matched rows to selection and returns the number of them.
	//! If scores isn't nullptr, the score of each matched row is set to
	//! it in the same order.
	idx_t Match(const Vector &texts, idx_t count, SelectionVector &selection, vector<double> *scores);
	//! Writes whether each text matches to result. A NULL text is NULL.
	void MatchBoolean(const Vector &texts, idx_t count, Vector &result);

private:
	//! Searches texts and returns the result set or nullptr for a blank
	//! query. The record IDs of texts are set to ids.
	grn_obj *Search(const Vector &texts);

	bool blank_query;
	// query_context must be destroyed after the other Groonga objects.
	GroongaQueryContext query_context;
	grn_ctx *ctx;
	grn::TextBulk text;
	grn::UniqueObj result_set;
	vector<grn_id> ids;
};

} // namespace duckdb
