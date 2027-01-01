/*
  Copyright (C) 2027  Sutou Kouhei <kou@clear-code.com>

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

#include "ducknga/index.hpp"

#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/execution/index/index_lock.hpp"
#include "duckdb/execution/index/index_type.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/index_entry.hpp"
#include "duckdb/storage/table/table_index_list.hpp"
#include "duckdb/storage/table_io_manager.hpp"

#include <groonga/plugin.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <queue>

namespace duckdb {

namespace {

// Groonga's flags are signed int macros.
// NOLINTBEGIN(bugprone-signed-bitwise,hicpp-signed-bitwise)
constexpr grn_table_flags TABLE_FLAGS = GRN_OBJ_TABLE_HASH_KEY;
constexpr grn_table_flags LEXICON_FLAGS = GRN_OBJ_TABLE_PAT_KEY;
constexpr grn_column_flags INDEX_FLAGS = GRN_OBJ_COLUMN_INDEX | GRN_OBJ_WITH_POSITION;
constexpr grn_table_flags PERSISTENT_FLAGS = GRN_OBJ_PERSISTENT;
constexpr grn_table_sort_flags SORT_ASCENDING = GRN_TABLE_SORT_ASC;
constexpr grn_table_sort_flags SORT_DESCENDING = GRN_TABLE_SORT_DESC;
constexpr uint8_t TEXT_FLAGS = GRN_OBJ_DO_SHALLOW_COPY;
// NOLINTEND(bugprone-signed-bitwise,hicpp-signed-bitwise)

// Makes the bulk refer to the data without copying it. The bulk must
// be initialized with TEXT_FLAGS. This is GRN_TEXT_SET_REF() without
// a C-style cast.
void SetText(grn_obj *bulk, const char *data, idx_t size) {
	auto head = const_cast<char *>(data); // NOLINT: Groonga doesn't change it
	bulk->u.b.head = head;
	bulk->u.b.curr = head + size;
}

constexpr unsigned int SECTION = 1;

// Pending deletes are applied when their texts exceed this.
constexpr idx_t MAX_PENDING_DELETES_SIZE = 64ULL * 1024 * 1024;

// Paths and names in the Groonga database on DuckngaIndexStorage.
constexpr const char *DATABASE_PATH = "ducknga.db";
constexpr const char *TABLE_NAME = "Records";
constexpr const char *LEXICON_NAME = "Lexicon";
constexpr const char *INDEX_NAME = "index";
constexpr const char *INDEX_FULL_NAME = "Lexicon.index";

DuckngaTextOptions ParseOptions(const case_insensitive_map_t<Value> &options) {
	DuckngaTextOptions parsed;
	for (auto &option : options) {
		auto &name = option.first;
		auto &value = option.second;
		string *target = nullptr;
		if (StringUtil::CIEquals(name, DUCKNGA_TOKENIZER_OPTION)) {
			target = &parsed.tokenizer;
		} else if (StringUtil::CIEquals(name, DUCKNGA_NORMALIZER_OPTION)) {
			target = &parsed.normalizer;
		} else {
			throw BinderException("ducknga: unknown DUCKNGA index option: <%s>", name);
		}
		if (value.IsNull() || value.type().id() != LogicalTypeId::VARCHAR) {
			throw BinderException("ducknga: DUCKNGA index option <%s> must be a string: <%s>", name, value.ToString());
		}
		*target = StringValue::Get(value);
	}
	return parsed;
}

} // namespace

DuckngaIndex::DuckngaIndex(const Identifier &name, IndexConstraintType constraint_type,
                           const vector<column_t> &column_ids, TableIOManager &table_io_manager,
                           const vector<unique_ptr<Expression>> &unbound_expressions, AttachedDatabase &db,
                           const case_insensitive_map_t<Value> &options, const IndexStorageInfo &storage_info,
                           bool is_delta_p)
    : BoundIndex(name, TYPE_NAME, constraint_type, column_ids, table_io_manager, unbound_expressions, db),
      ctx_owner(DuckngaOpenGroongaContext("ducknga")), ctx(ctx_owner.get()),
      storage(make_uniq<DuckngaIndexStorage>(ctx, table_io_manager.GetIndexBlockManager())), groonga_db(ctx, nullptr),
      text(ctx, TEXT_FLAGS) {
	this->options = ParseOptions(options);
	is_delta = is_delta_p;
	ctx->encoding = GRN_ENC_UTF8;
	if (is_delta) {
		return;
	}
	grn_ctx_set_io_backend(ctx, storage->Backend());
	CheckError("set IO backend");
	if (storage_info.IsValid()) {
		storage->Load(storage_info);
	}
	// An empty index may not have a Groonga database yet.
	if (storage->HasFiles()) {
		OpenGroongaDatabase();
	}
}

void DuckngaIndex::AddCollections(vector<unique_ptr<ColumnDataCollection>> &collections) {
	struct Stream {
		ColumnDataCollection &collection;
		ColumnDataScanState scan_state;
		DataChunk chunk;
		idx_t position = 0;

		explicit Stream(ColumnDataCollection &collection_p) : collection(collection_p) {
			collection.InitializeScan(scan_state);
			collection.InitializeScanChunk(chunk);
		}

		bool Next() {
			position++;
			if (position < chunk.size()) {
				return true;
			}
			position = 0;
			chunk.Reset();
			collection.Scan(scan_state, chunk);
			return chunk.size() > 0;
		}

		row_t RowID() {
			return FlatVector::GetData<row_t>(chunk.data[1])[position];
		}

		const string_t &Value() {
			return FlatVector::GetData<string_t>(chunk.data[0])[position];
		}
	};

	vector<unique_ptr<Stream>> streams;
	using Head = std::pair<row_t, idx_t>;
	std::priority_queue<Head, vector<Head>, std::greater<Head>> heads;
	for (auto &collection : collections) {
		auto stream = make_uniq<Stream>(*collection);
		if (stream->Next()) {
			heads.emplace(stream->RowID(), streams.size());
		}
		streams.push_back(std::move(stream));
	}

	lock_guard<mutex> guard(groonga_lock);
	EnsureGroongaDatabaseLocked();
	while (!heads.empty()) {
		auto i = heads.top().second;
		heads.pop();
		auto &stream = *streams[i];
		AddRecordLocked(stream.RowID(), stream.Value());
		if (stream.Next()) {
			heads.emplace(stream.RowID(), i);
		}
	}
}

DuckngaIndexStats DuckngaIndex::GetStats() const {
	lock_guard<mutex> guard(groonga_lock);
	if (!groonga_db) {
		return {0, 0};
	}
	ApplyPendingDeletesLocked();
	return {grn_table_size(ctx, table), grn_table_size(ctx, lexicon)};
}

bool DuckngaIndex::Search(const string &query, vector<row_t> &row_ids, vector<double> *scores,
                          const DuckngaSearchLimit &limit) const {
	row_ids.clear();
	if (scores) {
		scores->clear();
	}
	if (DuckngaIsBlankQuery(query)) {
		return false;
	}
	lock_guard<mutex> guard(groonga_lock);
	if (!groonga_db) {
		return false;
	}
	ApplyPendingDeletesLocked();

	auto tag = StringUtil::Format("ducknga: index <%s>", name.GetIdentifierName());
	auto expr = DuckngaParseQuery(ctx, table, index, query, tag);

	grn::UniqueObj result(ctx, grn_table_select(ctx, table, expr.get(), nullptr, GRN_OP_OR));
	CheckError("select");
	auto n_hits = grn_table_size(ctx, result.get());
	auto truncated = limit.order != DuckngaSearchOrder::NONE && n_hits > limit.limit;
	// Sorting by score is done by Groonga. Sorting by row ID is done
	// here because Groonga's sort by _key is slower than converting all
	// hits to row IDs and selecting the smallest ones.
	auto sort_by_groonga = truncated && limit.order != DuckngaSearchOrder::ROW_ID;
	unique_ptr<GroongaScoreReader> score_reader;
	if (scores || sort_by_groonga) {
		score_reader = make_uniq<GroongaScoreReader>(ctx, result.get(), tag);
	}
	// The values of the sorted table are the record IDs of result.
	grn::UniqueObj sorted(ctx, nullptr);
	if (sort_by_groonga) {
		grn_table_sort_key sort_key {};
		sort_key.key = score_reader->Accessor();
		sort_key.flags = limit.order == DuckngaSearchOrder::SCORE_DESCENDING ? SORT_DESCENDING : SORT_ASCENDING;
		sorted.reset(grn_table_create(ctx, nullptr, 0, nullptr, GRN_OBJ_TABLE_NO_KEY, nullptr, result.get()));
		CheckError("create sorted table");
		grn_table_sort(ctx, result.get(), 0, NumericCast<int>(limit.limit), sorted.get(), &sort_key, 1);
		CheckError("sort");
	}

	vector<std::pair<row_t, double>> hits;
	hits.reserve(sort_by_groonga ? limit.limit : n_hits);
	auto cursor = grn_table_cursor_open(ctx, sorted ? sorted.get() : result.get(), nullptr, 0, nullptr, 0, 0, -1, 0);
	CheckError("open cursor");
	grn_id id;
	while ((id = grn_table_cursor_next(ctx, cursor)) != GRN_ID_NIL) {
		auto result_id = id;
		if (sorted) {
			void *value = nullptr;
			grn_table_cursor_get_value(ctx, cursor, &value);
			memcpy(&result_id, value, sizeof(grn_id));
		}
		grn_id record_id = GRN_ID_NIL;
		if (grn_table_get_key(ctx, result.get(), result_id, &record_id, sizeof(grn_id)) != sizeof(grn_id)) {
			continue;
		}
		row_t row_id = 0;
		if (grn_table_get_key(ctx, table, record_id, &row_id, sizeof(row_t)) != sizeof(row_t)) {
			continue;
		}
		hits.emplace_back(row_id, scores ? score_reader->Read(result_id) : 0.0);
	}
	grn_table_cursor_close(ctx, cursor);
	CheckError("close cursor");
	if (truncated && !sort_by_groonga) {
		std::nth_element(hits.begin(), hits.begin() + NumericCast<int64_t>(limit.limit), hits.end());
		hits.resize(limit.limit);
	}
	std::sort(hits.begin(), hits.end());
	row_ids.reserve(hits.size());
	if (scores) {
		scores->reserve(hits.size());
	}
	for (auto &hit : hits) {
		row_ids.push_back(hit.first);
		if (scores) {
			scores->push_back(hit.second);
		}
	}
	return truncated;
}

ErrorData DuckngaIndex::Append(IndexLock &lock, DataChunk &chunk, Vector &row_ids) {
	try {
		DataChunk keys;
		keys.Initialize(Allocator::DefaultAllocator(), logical_types);
		ExecuteExpressions(chunk, keys);
		lock_guard<mutex> guard(groonga_lock);
		AddKeysLocked(keys, row_ids);
	} catch (std::exception &exception) {
		return ErrorData(exception);
	}
	return ErrorData();
}

ErrorData DuckngaIndex::Insert(IndexLock &lock, DataChunk &chunk, Vector &row_ids) {
	return Append(lock, chunk, row_ids);
}

void DuckngaIndex::ResetStorage(IndexLock &lock) {
	lock_guard<mutex> guard(groonga_lock);
	// This is also called on shutdown. So this doesn't create a new
	// Groonga database here. It's created when it's needed.
	CloseGroongaDatabaseLocked();
	storage->Reset();
}

idx_t DuckngaIndex::TryDelete(IndexLock &lock, DataChunk &entries, Vector &row_ids,
                              optional_ptr<SelectionVector> deleted_sel,
                              optional_ptr<SelectionVector> non_deleted_sel) {
	DataChunk keys;
	keys.Initialize(Allocator::DefaultAllocator(), logical_types);
	ExecuteExpressions(entries, keys);
	auto values = keys.data[0].Values<string_t>();
	auto ids = row_ids.Values<row_t>();

	lock_guard<mutex> guard(groonga_lock);
	EnsureGroongaDatabaseLocked();
	idx_t n_deleted = 0;
	idx_t n_non_deleted = 0;
	for (idx_t i = 0; i < keys.size(); i++) {
		auto value = values[i];
		auto row_id = ids[i].GetValue();
		// A delta index has all rows in it including NULL.
		auto deleted = is_delta && delta_texts.erase(row_id) > 0;
		if (value.IsValid()) {
			deleted = AddPendingDeleteLocked(row_id, value.GetValue()) || deleted;
		} else if (!is_delta) {
			// NULL isn't indexed. So there is nothing to delete.
			deleted = true;
		}
		if (deleted) {
			if (deleted_sel) {
				deleted_sel->set_index(n_deleted, i);
			}
			n_deleted++;
		} else {
			if (non_deleted_sel) {
				non_deleted_sel->set_index(n_non_deleted, i);
			}
			n_non_deleted++;
		}
	}
	return n_deleted;
}

bool DuckngaIndex::MergeIndexes(IndexLock &lock, BoundIndex &other_index) {
	throw NotImplementedException("ducknga: DUCKNGA index doesn't support merging indexes");
}

bool DuckngaIndex::SupportsDeltaIndexes() const {
	return true;
}

unique_ptr<BoundIndex> DuckngaIndex::CreateEmptyCopy(IndexConstraintType constraint_type) const {
	case_insensitive_map_t<Value> copy_options;
	copy_options[DUCKNGA_TOKENIZER_OPTION] = Value(options.tokenizer);
	copy_options[DUCKNGA_NORMALIZER_OPTION] = Value(options.normalizer);
	return make_uniq<DuckngaIndex>(name, constraint_type, GetColumnIds(), table_io_manager, unbound_expressions, db,
	                               copy_options, IndexStorageInfo(), true);
}

ErrorData DuckngaIndex::MergeCheckpointDelta(IndexDeltaType type, BoundIndex &delta_index) {
	try {
		auto &delta = delta_index.Cast<DuckngaIndex>();
		// The rows in row ID order.
		vector<std::pair<row_t, string>> records;
		{
			lock_guard<mutex> guard(delta.groonga_lock);
			for (auto &entry : delta.delta_texts) {
				if (!entry.second.is_null) {
					records.emplace_back(entry.first, entry.second.text);
				}
			}
		}
		lock_guard<mutex> guard(groonga_lock);
		EnsureGroongaDatabaseLocked();
		switch (type) {
		case IndexDeltaType::ADDED_DATA_DURING_CHECKPOINT:
			ApplyPendingDeletesLocked();
			for (auto &record : records) {
				AddRecordLocked(record.first, string_t(record.second));
			}
			break;
		case IndexDeltaType::REMOVED_DATA_DURING_CHECKPOINT:
			for (auto &record : records) {
				AddPendingDeleteLocked(record.first, string_t(record.second));
			}
			break;
		default:
			throw InternalException("ducknga: index <%s>: unsupported delta type", name.GetIdentifierName());
		}
	} catch (std::exception &exception) {
		return ErrorData(exception);
	}
	return ErrorData();
}

void DuckngaIndex::Vacuum(IndexLock &lock) {
}

idx_t DuckngaIndex::GetInMemorySize(IndexLock &lock) const {
	return storage->GetInMemorySize();
}

void DuckngaIndex::Verify(IndexLock &lock) {
}

string DuckngaIndex::ToString(IndexLock &lock, bool display_ascii) {
	return StringUtil::Format("%s index %s (tokenizer: %s, normalizer: %s)", TYPE_NAME, name.GetIdentifierName(),
	                          options.GetTokenizer(), options.GetNormalizer());
}

void DuckngaIndex::VerifyAllocations(IndexLock &lock) {
}

void DuckngaIndex::VerifyBuffers(IndexLock &lock) {
}

string DuckngaIndex::GetConstraintViolationMessage(VerifyExistenceType verify_type, idx_t failed_index,
                                                   DataChunk &input) const {
	return "ducknga: DUCKNGA index doesn't support constraints";
}

void DuckngaIndex::DisownStorage(IndexLock &lock) {
	lock_guard<mutex> guard(groonga_lock);
	CloseGroongaDatabaseLocked();
	storage->DisownBlocks();
}

IndexStorageInfo DuckngaIndex::SerializeToDisk(QueryContext context, const case_insensitive_map_t<Value> &options) {
	IndexLock index_lock(*this);
	lock_guard<mutex> guard(groonga_lock);
	FlushLocked();
	storage->SerializeBlocks(context);
	return CreateStorageInfo(options);
}

IndexStorageInfo DuckngaIndex::SerializeToWAL(const case_insensitive_map_t<Value> &options) {
	lock_guard<mutex> guard(groonga_lock);
	FlushLocked();
	auto buffers = storage->InitSerializationToWAL();
	auto info = CreateStorageInfo(options);
	info.buffers.push_back(std::move(buffers));
	return info;
}

void DuckngaIndex::CreateGroongaDatabase() {
	// A delta index has a temporary database in memory. Temporary
	// tables can't have names.
	grn_table_flags persistent = is_delta ? 0U : PERSISTENT_FLAGS;
	auto table_name = is_delta ? nullptr : TABLE_NAME;
	auto lexicon_name = is_delta ? nullptr : LEXICON_NAME;
	auto name_size = [](const char *name) {
		return name ? static_cast<unsigned int>(strlen(name)) : 0U;
	};
	groonga_db.reset(grn_db_create(ctx, is_delta ? nullptr : DATABASE_PATH, nullptr));
	CheckError("create database");
	table = grn_table_create(ctx, table_name, name_size(table_name), nullptr, TABLE_FLAGS | persistent,
	                         grn_ctx_at(ctx, GRN_DB_INT64), nullptr);
	CheckError("create table");
	lexicon = grn_table_create(ctx, lexicon_name, name_size(lexicon_name), nullptr, LEXICON_FLAGS | persistent,
	                           grn_ctx_at(ctx, GRN_DB_SHORT_TEXT), nullptr);
	CheckError("create lexicon");
	SetModule(GRN_INFO_DEFAULT_TOKENIZER, DUCKNGA_TOKENIZER_OPTION, options.GetTokenizer());
	SetModule(GRN_INFO_NORMALIZER, DUCKNGA_NORMALIZER_OPTION, options.GetNormalizer());
	index = grn_column_create(ctx, lexicon, INDEX_NAME, strlen(INDEX_NAME), nullptr, INDEX_FLAGS | persistent, table);
	CheckError("create index");
}

void DuckngaIndex::OpenGroongaDatabase() {
	groonga_db.reset(grn_db_open(ctx, DATABASE_PATH));
	CheckError("open database");
	table = grn_ctx_get(ctx, TABLE_NAME, -1);
	CheckError("open table");
	lexicon = grn_ctx_get(ctx, LEXICON_NAME, -1);
	CheckError("open lexicon");
	index = grn_ctx_get(ctx, INDEX_FULL_NAME, -1);
	CheckError("open index");
	if (!table || !lexicon || !index) {
		throw IOException("ducknga: index <%s>: broken Groonga database", name.GetIdentifierName());
	}
}

void DuckngaIndex::EnsureGroongaDatabaseLocked() {
	if (!groonga_db) {
		CreateGroongaDatabase();
	}
}

void DuckngaIndex::CloseGroongaDatabaseLocked() {
	// The changes are discarded. So closing doesn't need to write back
	// mappings to the storage.
	storage->Discard();
	pending_deletes.clear();
	pending_deletes_size = 0;
	delta_texts.clear();
	table = nullptr;
	lexicon = nullptr;
	index = nullptr;
	groonga_db.reset();
}

void DuckngaIndex::ApplyPendingDeletesLocked() const {
	if (pending_deletes.empty()) {
		return;
	}
	std::sort(pending_deletes.begin(), pending_deletes.end(),
	          [](const PendingDelete &a, const PendingDelete &b) { return a.id < b.id; });
	idx_t n_applied = 0;
	try {
		for (; n_applied < pending_deletes.size(); n_applied++) {
			auto &pending_delete = pending_deletes[n_applied];
			SetText(*text, pending_delete.text.data(), pending_delete.text.size());
			grn_column_index_update(ctx, index, pending_delete.id, SECTION, *text, nullptr);
			CheckError("delete from index");
			grn_table_delete_by_id(ctx, table, pending_delete.id);
			CheckError("delete record");
		}
	} catch (...) {
		// The rest are applied later. A record ID may be reused. So
		// applied deletes must not be applied again.
		for (idx_t i = 0; i < n_applied; i++) {
			pending_deletes_size -= pending_deletes[i].text.size();
		}
		pending_deletes.erase(pending_deletes.begin(), pending_deletes.begin() + NumericCast<int64_t>(n_applied));
		throw;
	}
	pending_deletes.clear();
	pending_deletes_size = 0;
}

bool DuckngaIndex::AddPendingDeleteLocked(row_t row_id, const string_t &value) {
	auto id = grn_table_get(ctx, table, &row_id, sizeof(row_t));
	CheckError("find record");
	if (id == GRN_ID_NIL) {
		return false;
	}
	pending_deletes.push_back({id, value.GetString()});
	pending_deletes_size += value.GetSize();
	if (pending_deletes_size > MAX_PENDING_DELETES_SIZE) {
		ApplyPendingDeletesLocked();
	}
	return true;
}

void DuckngaIndex::FlushLocked() {
	if (!groonga_db) {
		return;
	}
	ApplyPendingDeletesLocked();
	grn_obj_flush_recursive(ctx, groonga_db.get());
	CheckError("flush");
}

IndexStorageInfo DuckngaIndex::CreateStorageInfo(const case_insensitive_map_t<Value> &options) {
	IndexStorageInfo info(name);
	info.root = 0;
	info.options = options;
	storage->FillInfo(info);
	return info;
}

void DuckngaIndex::AddKeysLocked(DataChunk &keys, Vector &row_ids) {
	EnsureGroongaDatabaseLocked();
	// A deleted row ID may be appended again.
	ApplyPendingDeletesLocked();
	auto values = keys.data[0].Values<string_t>();
	auto ids = row_ids.Values<row_t>();
	idx_t n_added = 0;
	try {
		for (; n_added < keys.size(); n_added++) {
			auto value = values[n_added];
			auto row_id = ids[n_added].GetValue();
			if (value.IsValid()) {
				AddRecordLocked(row_id, value.GetValue());
			}
			if (is_delta) {
				auto &delta_text = delta_texts[row_id];
				delta_text.is_null = !value.IsValid();
				if (value.IsValid()) {
					delta_text.text = value.GetValue().GetString();
				}
			}
		}
	} catch (std::exception &exception) {
		// DuckDB reverts only the chunks before a failed chunk. The rows
		// of the failed chunk must be removed here.
		ErrorData error(exception);
		try {
			for (idx_t i = 0; i < n_added; i++) {
				auto value = values[i];
				auto row_id = ids[i].GetValue();
				if (is_delta) {
					delta_texts.erase(row_id);
				}
				if (!value.IsValid()) {
					continue;
				}
				RemoveRecordLocked(row_id, value.GetValue());
			}
		} catch (std::exception &revert_exception) {
			throw FatalException("ducknga: index <%s>: failed to revert a failed append: %s: %s",
			                     name.GetIdentifierName(), error.RawMessage(), revert_exception.what());
		}
		error.Throw();
	}
}

void DuckngaIndex::AddRecordLocked(row_t row_id, const string_t &value) {
	grn_id id = GRN_ID_NIL;
	try {
		int added = 0;
		auto new_id = grn_table_add(ctx, table, &row_id, sizeof(row_t), &added);
		CheckError("add record");
		if (!added) {
			throw InternalException("ducknga: index <%s>: row ID is already indexed: %lld", name.GetIdentifierName(),
			                        row_id);
		}
		id = new_id;
		SetText(*text, value.GetData(), value.GetSize());
		grn_column_index_update(ctx, index, id, SECTION, nullptr, *text);
		CheckError("update index");
	} catch (std::exception &exception) {
		if (id == GRN_ID_NIL) {
			throw;
		}
		// The record may be in the index partially.
		ErrorData error(exception);
		try {
			RemoveRecordLocked(row_id, value);
		} catch (std::exception &revert_exception) {
			throw FatalException("ducknga: index <%s>: failed to revert a failed change: %s: %s",
			                     name.GetIdentifierName(), error.RawMessage(), revert_exception.what());
		}
		error.Throw();
	}
}

void DuckngaIndex::RemoveRecordLocked(row_t row_id, const string_t &value) {
	auto id = grn_table_get(ctx, table, &row_id, sizeof(row_t));
	CheckError("find record");
	if (id == GRN_ID_NIL) {
		return;
	}
	SetText(*text, value.GetData(), value.GetSize());
	grn_column_index_update(ctx, index, id, SECTION, *text, nullptr);
	CheckError("delete from index");
	grn_table_delete_by_id(ctx, table, id);
	CheckError("delete record");
}

void DuckngaIndex::CheckError(const char *tag) const {
	if (ctx->rc != GRN_SUCCESS) {
		string message = ctx->errbuf;
		// Some Groonga functions don't clear the last error.
		grn_plugin_clear_error(ctx);
		throw IOException("ducknga: index <%s>: failed to %s: %s", name.GetIdentifierName(), tag, message);
	}
}

void DuckngaIndex::SetModule(grn_info_type type, const char *label, const string &module) {
	SetText(*text, module.data(), module.size());
	grn_obj_set_info(ctx, lexicon, type, *text);
	if (ctx->rc != GRN_SUCCESS) {
		throw InvalidInputException("ducknga: index <%s>: invalid %s: <%s>: %s", name.GetIdentifierName(), label,
		                            module, ctx->errbuf);
	}
}

namespace {

// Records are added in finalize in row ID order. Groonga's record IDs
// follow row IDs then. DuckDB deletes rows in row ID order. Deleting
// scattered record IDs is 3 times slower because they touch more
// chunks in Groonga's inverted index.
class DuckngaIndexBuildGlobalState : public IndexBuildGlobalState {
public:
	unique_ptr<DuckngaIndex> index;
	mutex lock;
	vector<unique_ptr<ColumnDataCollection>> collections;
};

// Each thread scans row groups in row ID order. So each collection is
// sorted by row ID.
class DuckngaIndexBuildLocalState : public IndexBuildLocalState {
public:
	unique_ptr<ColumnDataCollection> collection;
	ColumnDataAppendState append_state;
	DataChunk chunk;
};

unique_ptr<IndexBuildBindData> DuckngaIndexBuildBind(IndexBuildBindInput &input) {
	if (input.info.constraint_type != IndexConstraintType::NONE) {
		throw BinderException("ducknga: DUCKNGA index can't be a constraint");
	}
	if (input.expressions.size() != 1 || input.expressions[0]->GetReturnType().id() != LogicalTypeId::VARCHAR) {
		throw BinderException("ducknga: DUCKNGA index supports only one VARCHAR column");
	}
	ParseOptions(input.info.options);
	return nullptr;
}

unique_ptr<IndexBuildGlobalState> DuckngaIndexBuildGlobalInit(IndexBuildInitGlobalStateInput &input) {
	auto state = make_uniq<DuckngaIndexBuildGlobalState>();
	auto &storage = input.table.GetStorage();
	state->index =
	    make_uniq<DuckngaIndex>(input.info.GetIndexName(), input.info.constraint_type, input.storage_ids,
	                            TableIOManager::Get(storage), input.expressions, storage.db, input.info.options);
	return std::move(state);
}

unique_ptr<IndexBuildLocalState> DuckngaIndexBuildLocalInit(IndexBuildInitLocalStateInput &input) {
	auto state = make_uniq<DuckngaIndexBuildLocalState>();
	vector<LogicalType> types = {LogicalType::VARCHAR, LogicalType::ROW_TYPE};
	state->collection = make_uniq<ColumnDataCollection>(BufferManager::GetBufferManager(input.context), types);
	state->collection->InitializeAppend(state->append_state);
	state->chunk.InitializeEmpty(types);
	return std::move(state);
}

void DuckngaIndexBuildSink(IndexBuildSinkInput &input, DataChunk &key_chunk, DataChunk &row_chunk) {
	auto &state = input.local_state.Cast<DuckngaIndexBuildLocalState>();
	state.chunk.data[0].Reference(key_chunk.data[0]);
	state.chunk.data[1].Reference(row_chunk.data[0]);
	state.chunk.CheckCardinality(key_chunk.size());
	state.collection->Append(state.append_state, state.chunk);
}

void DuckngaIndexBuildCombine(IndexBuildCombineInput &input) {
	auto &global_state = input.global_state.Cast<DuckngaIndexBuildGlobalState>();
	auto &local_state = input.local_state.Cast<DuckngaIndexBuildLocalState>();
	lock_guard<mutex> guard(global_state.lock);
	global_state.collections.push_back(std::move(local_state.collection));
}

unique_ptr<BoundIndex> DuckngaIndexBuildFinalize(IndexBuildFinalizeInput &input) {
	auto &state = input.global_state.Cast<DuckngaIndexBuildGlobalState>();
	state.index->AddCollections(state.collections);
	state.collections.clear();
	return std::move(state.index);
}

unique_ptr<BoundIndex> DuckngaIndexCreateInstance(CreateIndexInput &input) {
	return make_uniq<DuckngaIndex>(input.name, input.constraint_type, input.column_ids, input.table_io_manager,
	                               input.unbound_expressions, input.db, input.options, input.storage_info);
}

} // namespace

vector<shared_ptr<IndexEntry>> DuckngaGetIndexEntries(ClientContext &context, DataTable &storage) {
	auto &table_info = *storage.GetDataTableInfo();
	table_info.BindIndexes(context, DuckngaIndex::TYPE_NAME);
	vector<shared_ptr<IndexEntry>> entries;
	for (auto entry : table_info.GetIndexes().IndexEntries()) {
		if (entry->GetBindState() == IndexBindState::BOUND && entry->GetIndexType() == DuckngaIndex::TYPE_NAME) {
			entries.push_back(entry);
		}
	}
	return entries;
}

void RegisterDuckngaIndexType(ExtensionLoader &loader) {
	IndexType index_type;
	index_type.name = DuckngaIndex::TYPE_NAME;
	index_type.create_instance = DuckngaIndexCreateInstance;
	index_type.build_bind = DuckngaIndexBuildBind;
	index_type.build_global_init = DuckngaIndexBuildGlobalInit;
	index_type.build_local_init = DuckngaIndexBuildLocalInit;
	index_type.build_sink = DuckngaIndexBuildSink;
	index_type.build_combine = DuckngaIndexBuildCombine;
	index_type.build_finalize = DuckngaIndexBuildFinalize;
	loader.GetDatabaseInstance().config.GetIndexTypes().RegisterIndexType(index_type);
}

} // namespace duckdb
