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

#pragma once

#include "ducknga/groonga_query_context.hpp"
#include "ducknga/index_storage.hpp"

#include "duckdb.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/index/bound_index.hpp"
#include "duckdb/storage/checkpoint/table_index_writer.hpp"

#include <groonga.hpp>

namespace duckdb {

class DataTable;

//! Which hits Search() returns when the number of hits is limited.
enum class DuckngaSearchOrder : uint8_t {
	//! All hits.
	NONE,
	//! The hits with the smallest row IDs.
	ROW_ID,
	//! The hits with the largest scores.
	SCORE_DESCENDING,
	//! The hits with the smallest scores.
	SCORE_ASCENDING
};

struct DuckngaSearchLimit {
	DuckngaSearchOrder order = DuckngaSearchOrder::NONE;
	idx_t limit = 0;
};

struct DuckngaIndexStats {
	idx_t n_records;
	idx_t n_terms;
};

//! A full text search index by Groonga: CREATE INDEX ... USING DUCKNGA.
//!
//! Each index has its own Groonga database on DuckngaIndexStorage. It
//! has a table whose keys are DuckDB row IDs, a lexicon and an index
//! column. The indexed texts aren't stored in Groonga.
class DuckngaIndex : public BoundIndex {
public:
	static constexpr const char *TYPE_NAME = "DUCKNGA";

	DuckngaIndex(const Identifier &name, IndexConstraintType constraint_type, const vector<column_t> &column_ids,
	             TableIOManager &table_io_manager, const vector<unique_ptr<Expression>> &unbound_expressions,
	             AttachedDatabase &db, const case_insensitive_map_t<Value> &options,
	             const IndexStorageInfo &storage_info = IndexStorageInfo(), bool is_delta = false);

	//! Adds evaluated keys in collections. It's for building an index.
	//! Each collection has keys and row IDs. Records are added in
	//! row ID order when each collection is sorted by row ID.
	void AddCollections(vector<unique_ptr<ColumnDataCollection>> &collections);

	DuckngaIndexStats GetStats() const;
	//! Sets the row IDs that match query in ascending order. query is in
	//! Groonga's query syntax. If scores isn't nullptr, the score of each
	//! row is set to it in the same order. If limit has an order, only
	//! the first limit.limit hits in the order are set and true is
	//! returned when some hits are dropped.
	bool Search(const string &query, vector<row_t> &row_ids, vector<double> *scores,
	            const DuckngaSearchLimit &limit = DuckngaSearchLimit()) const;
	const DuckngaTextOptions &GetOptions() const {
		return options;
	}

public:
	ErrorData Append(IndexLock &lock, DataChunk &chunk, Vector &row_ids) override;
	ErrorData Insert(IndexLock &lock, DataChunk &chunk, Vector &row_ids) override;
	void ResetStorage(IndexLock &lock) override;
	void DisownStorage(IndexLock &lock) override;
	idx_t TryDelete(IndexLock &lock, DataChunk &entries, Vector &row_ids,
	                optional_ptr<SelectionVector> deleted_sel = nullptr,
	                optional_ptr<SelectionVector> non_deleted_sel = nullptr) override;
	bool MergeIndexes(IndexLock &lock, BoundIndex &other_index) override;
	bool SupportsDeltaIndexes() const override;
	unique_ptr<BoundIndex> CreateEmptyCopy(IndexConstraintType constraint_type) const override;
	ErrorData MergeDelta(IndexDeltaType type, BoundIndex &delta_index, IndexAppendMode append_mode) override;
	void Vacuum(IndexLock &lock) override;
	idx_t GetInMemorySize(IndexLock &lock) const override;
	void Verify(IndexLock &lock) override;
	string ToString(IndexLock &lock, bool display_ascii = false) override;
	void VerifyAllocations(IndexLock &lock) override;
	void VerifyBuffers(IndexLock &lock) override;
	string GetConstraintViolationMessage(VerifyExistenceType verify_type, idx_t failed_index,
	                                     DataChunk &input) const override;
	IndexCheckpointResult Checkpoint(PartialBlockManager &partial_block_manager, StorageVersion version) override;
	IndexStorageInfo SerializeToWAL(StorageVersion storage_version) override;

private:
	void AddKeysLocked(DataChunk &keys, Vector &row_ids);
	void AddRecordLocked(row_t row_id, const string_t &value);
	//! Removes the record of the row now if it exists.
	void RemoveRecordLocked(row_t row_id, const string_t &value);
	void CheckError(const char *tag) const;
	void CreateGroongaDatabase();
	void OpenGroongaDatabase();
	//! Creates a Groonga database if it doesn't exist yet.
	void EnsureGroongaDatabaseLocked();
	//! Closes the Groonga database without writing back changes.
	void CloseGroongaDatabaseLocked();
	//! Applies pending deletes in Groonga's record ID order.
	void ApplyPendingDeletesLocked() const;
	//! Deletes the record of the row later if it exists. Returns whether
	//! it exists.
	bool AddPendingDeleteLocked(row_t row_id, const string_t &value);
	//! Writes all Groonga's changes back to the storage.
	void FlushLocked();
	IndexStorageInfo CreateStorageInfo();
	void SetModule(grn_info_type type, const char *label, const string &module);

	DuckngaTextOptions options;
	//! A delta index (CreateEmptyCopy()) has a temporary Groonga
	//! database in memory. It also keeps the texts of all rows including
	//! NULL because merging needs them and deleting must know whether a
	//! row is in it.
	bool is_delta;
	struct DeltaText {
		bool is_null;
		string text;
	};
	map<row_t, DeltaText> delta_texts;
	//! Groonga's context must be used by only one thread at a time.
	mutable mutex groonga_lock;
	// Members are destroyed in reverse order: the buffer, then the
	// database, then the storage that the database uses, then the
	// context.
	GroongaContext ctx_owner;
	grn_ctx *ctx;
	unique_ptr<DuckngaIndexStorage> storage;
	grn::UniqueObj groonga_db;
	grn_obj *table = nullptr;
	grn_obj *lexicon = nullptr;
	grn_obj *index = nullptr;
	//! This only refers to a text that is passed to Groonga. The text
	//! must be alive while Groonga uses this.
	mutable grn::TextBulk text;

	//! Deletes are applied later in Groonga's record ID order. DuckDB
	//! applies deletes of a parallel DELETE in a scrambled order.
	//! Deleting scattered record IDs is 3 times slower because they
	//! touch more chunks in Groonga's inverted index.
	struct PendingDelete {
		grn_id id;
		string text;
	};
	mutable vector<PendingDelete> pending_deletes;
	mutable idx_t pending_deletes_size = 0;
};

//! Returns the bound DUCKNGA indexes of the table.
vector<shared_ptr<IndexEntry>> DuckngaGetIndexEntries(ClientContext &context, DataTable &storage);

void RegisterDuckngaIndexType(ExtensionLoader &loader);

} // namespace duckdb
