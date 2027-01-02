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

#include "ducknga/index_scan.hpp"

#include "ducknga/groonga_query_context.hpp"
#include "ducknga/index.hpp"
#include "ducknga/query_function.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/function/table_function_input.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/dependency_list.hpp"
#include "duckdb/common/storage_compatibility.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/index_entry.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/storage/table/table_index_list.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/local_storage.hpp"

#include <algorithm>

namespace duckdb {

namespace {

constexpr const char *SCAN_FUNCTION_NAME = "ducknga_scan";
constexpr const char *SCORE_FUNCTION_NAME = "ducknga_score";
constexpr const char *SNIPPET_HTML_FUNCTION_NAME = "ducknga_snippet_html";
//! The ID of the virtual column for ducknga_score(). The column is
//! added to a table scan with ducknga_query() or ducknga_match().
//!
//! A virtual column ID is a number from VIRTUAL_COLUMN_START (2^63).
//! There is no registry of them. So "grn" in ASCII is used as the
//! offset to avoid conflicts with virtual columns of others.
constexpr column_t SCORE_COLUMN_OFFSET =
    (static_cast<column_t>('g') << 16U) | (static_cast<column_t>('r') << 8U) | static_cast<column_t>('n');
constexpr column_t SCORE_COLUMN_ID = (static_cast<column_t>(1) << 63U) + SCORE_COLUMN_OFFSET;

//! A scan of a table with ducknga_query()/ducknga_match(). With an
//! index, the index searches the committed rows. Without an index, the
//! committed rows are scanned and each chunk is searched by a temporary
//! index. It's used only when ducknga_score() is needed. The rows in the
//! transaction local storage are always searched per chunk because they
//! aren't in the index yet.
class DuckngaScanBindData : public TableFunctionData {
public:
	DuckngaScanBindData(DuckTableEntry &table_p, Identifier index_name_p, string query_p, DuckngaTextOptions options_p,
	                    idx_t text_column_p)
	    : table(table_p), index_name(std::move(index_name_p)), query(std::move(query_p)), options(std::move(options_p)),
	      text_column(text_column_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<DuckngaScanBindData>(table, index_name, query, options, text_column);
		copy->limit = limit;
		return std::move(copy);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<DuckngaScanBindData>();
		return &table == &other.table && index_name == other.index_name && query == other.query &&
		       options == other.options && text_column == other.text_column && limit.order == other.limit.order &&
		       limit.limit == other.limit.limit;
	}

	bool HasIndex() const {
		return !index_name.empty();
	}

	DuckTableEntry &table;
	//! Empty without an index.
	Identifier index_name;
	string query;
	//! For searching per chunk. They're the same as the index if there
	//! is an index.
	DuckngaTextOptions options;
	//! The position of the text column in the column IDs.
	idx_t text_column;
	//! Set by LIMIT pushdown. The scan returns at least the first
	//! limit.limit visible committed rows in the order and all local
	//! rows. LIMIT or ORDER BY ... LIMIT above the scan picks the rows.
	DuckngaSearchLimit limit;
};

enum class DuckngaScanMode : uint8_t {
	//! Fetch the committed rows by the row IDs from the index.
	FETCH,
	//! Scan the committed rows and keep the rows in the row IDs.
	FILTER,
	//! Scan the committed rows and search each chunk (no index).
	SEARCH
};

//! The rows are processed in parallel. Each thread claims a unit of
//! work: a range of the row IDs (FETCH) or a row group of the committed
//! rows (FILTER/SEARCH), then a row group of the transaction local
//! rows. The local rows are always searched per chunk because they
//! aren't in the index yet.
class DuckngaScanGlobalState : public GlobalTableFunctionState {
public:
	//! Row IDs must not be moved by vacuum until the scan finishes.
	StorageLockKey vacuum_lock;
	DuckngaScanMode mode = DuckngaScanMode::SEARCH;
	//! The matched committed row IDs in ascending order and their scores.
	vector<row_t> row_ids;
	vector<double> scores;
	//! The next range of row_ids to fetch.
	atomic<idx_t> next_fetch_range {0};
	idx_t n_fetch_ranges = 0;

	//! The output columns as positions in the column IDs.
	vector<idx_t> output_columns;
	bool needs_score = false;

	//! The columns read from the committed rows. FETCH/FILTER: the
	//! output columns except the score, and the row ID. SEARCH: the same
	//! as search_column_ids.
	vector<StorageIndex> committed_column_ids;
	vector<LogicalType> committed_types;
	//! The position of the row ID column in committed_column_ids
	//! (FETCH/FILTER).
	idx_t committed_row_id_column = 0;
	//! The position of each output column in committed_column_ids.
	//! INVALID_INDEX is the score.
	vector<idx_t> committed_output_columns;
	ParallelTableScanState committed_parallel_state;

	//! The columns read to search each chunk: the output columns except
	//! the score, and the text column.
	vector<StorageIndex> search_column_ids;
	vector<LogicalType> search_types;
	idx_t search_text_column = 0;
	vector<idx_t> search_output_columns;
	ParallelTableScanState local_parallel_state;
	//! The batch indexes of the local rows start from this. It must be
	//! larger than the batch indexes of the committed rows.
	idx_t local_batch_index_base = 0;

	idx_t max_threads = 1;

	idx_t MaxThreads() const override {
		return max_threads;
	}
};

class DuckngaScanLocalState : public LocalTableFunctionState {
public:
	explicit DuckngaScanLocalState(ClientContext &context) : fetch_state(context) {
	}

	bool committed_done = false;
	bool local_done = false;
	idx_t batch_index = 0;
	//! FETCH: the current range of row_ids.
	idx_t fetch_offset = 0;
	idx_t fetch_end = 0;
	ColumnFetchState fetch_state;
	//! FILTER: the next row ID to compare.
	idx_t filter_offset = 0;
	TableScanState committed_scan_state;
	DataChunk committed_chunk;
	TableScanState local_scan_state;
	DataChunk search_chunk;
	//! Created when it's needed because it creates a Groonga database.
	unique_ptr<GroongaChunkMatcher> matcher;
	vector<double> scores;
};

shared_ptr<IndexEntry> FindIndex(ClientContext &context, DuckTableEntry &table, const Identifier &index_name) {
	for (auto &entry : DuckngaGetIndexEntries(context, table.GetStorage())) {
		if (entry->GetName() == index_name) {
			return entry;
		}
	}
	return nullptr;
}

//! Returns the DUCKNGA index for the column if it exists. Only an index
//! for a plain column is used because the rows in the transaction local
//! storage are searched per chunk by the column.
shared_ptr<IndexEntry> FindColumnIndex(ClientContext &context, DuckTableEntry &table, LogicalIndex column) {
	auto &column_definition = table.GetColumns().GetColumn(column);
	if (column_definition.Generated()) {
		return nullptr;
	}
	auto physical = column_definition.Physical().index;
	for (auto &entry : DuckngaGetIndexEntries(context, table.GetStorage())) {
		auto index = entry->GetReadHandle<DuckngaIndex>();
		auto &column_ids = index->GetColumnIds();
		if (column_ids.size() != 1 || column_ids[0] != physical) {
			continue;
		}
		if (index->CopyUnboundExpression(0)->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			continue;
		}
		return entry;
	}
	return nullptr;
}

LogicalType GetColumnType(DuckTableEntry &table, const ColumnIndex &column_index) {
	if (column_index.IsRowIdColumn()) {
		return LogicalType::ROW_TYPE;
	}
	if (column_index.HasType()) {
		return column_index.GetScanType();
	}
	return table.GetColumns().GetColumn(column_index.ToLogical()).Type();
}

//! Searches the index and its delta indexes. The delta indexes have the
//! rows that are deleted but may be still visible to other transactions
//! and the rows that are added during a checkpoint. Invisible rows are
//! removed when they are read from the table.
bool SearchIndex(const IndexReadHandle<DuckngaIndex> &index, const string &query, vector<row_t> &row_ids,
                 vector<double> *scores, const DuckngaSearchLimit &limit) {
	auto truncated = index->Search(query, row_ids, scores, limit);
	for (auto type : {IndexDeltaType::DELETED_ROWS_IN_USE, IndexDeltaType::ADDED_DATA}) {
		auto delta = index.FindDelta(type);
		if (!delta) {
			continue;
		}
		vector<row_t> delta_row_ids;
		vector<double> delta_scores;
		truncated = delta->Search(query, delta_row_ids, scores ? &delta_scores : nullptr, limit) || truncated;
		if (delta_row_ids.empty()) {
			continue;
		}
		// Merge sorted row IDs. A row may be in both of them.
		vector<row_t> merged_row_ids;
		vector<double> merged_scores;
		merged_row_ids.reserve(row_ids.size() + delta_row_ids.size());
		idx_t i = 0;
		idx_t j = 0;
		while (i < row_ids.size() || j < delta_row_ids.size()) {
			auto from_main = j == delta_row_ids.size() || (i < row_ids.size() && row_ids[i] <= delta_row_ids[j]);
			if (from_main && j < delta_row_ids.size() && delta_row_ids[j] == row_ids[i]) {
				j++;
			}
			auto &k = from_main ? i : j;
			merged_row_ids.push_back(from_main ? row_ids[k] : delta_row_ids[k]);
			if (scores) {
				merged_scores.push_back(from_main ? (*scores)[k] : delta_scores[k]);
			}
			k++;
		}
		row_ids = std::move(merged_row_ids);
		if (scores) {
			*scores = std::move(merged_scores);
		}
	}
	return truncated;
}

//! Counts the rows in row_ids that are visible to transaction.
idx_t CountVisibleRows(ClientContext &context, DuckTransaction &transaction, DataTable &storage,
                       vector<row_t> &row_ids) {
	vector<StorageIndex> column_ids;
	column_ids.emplace_back(COLUMN_IDENTIFIER_ROW_ID);
	DataChunk chunk;
	chunk.Initialize(context, {LogicalType::ROW_TYPE});
	ColumnFetchState fetch_state(context);
	idx_t n_visible = 0;
	for (idx_t start = 0; start < row_ids.size(); start += STANDARD_VECTOR_SIZE) {
		auto count = MinValue<idx_t>(row_ids.size() - start, STANDARD_VECTOR_SIZE);
		Vector vector(LogicalType::ROW_TYPE, data_ptr_cast(row_ids.data() + start), count);
		chunk.Reset();
		storage.Fetch(transaction, chunk, column_ids, vector, count, fetch_state);
		n_visible += chunk.size();
	}
	return n_visible;
}

unique_ptr<GlobalTableFunctionState> DuckngaScanInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind_data = input.bind_data->Cast<DuckngaScanBindData>();
	auto &table = bind_data.table;
	auto &storage = table.GetStorage();
	auto state = make_uniq<DuckngaScanGlobalState>();

	if (input.projection_ids.empty()) {
		for (idx_t i = 0; i < input.column_indexes.size(); i++) {
			state->output_columns.push_back(i);
		}
	} else {
		for (auto id : input.projection_ids) {
			state->output_columns.push_back(id);
		}
	}
	auto is_score = [&](idx_t position) {
		return input.column_indexes[position].GetPrimaryIndex() == SCORE_COLUMN_ID;
	};
	for (auto position : state->output_columns) {
		state->needs_score = state->needs_score || is_score(position);
	}

	// The columns to search each chunk.
	auto add_search_column = [&](idx_t position) {
		auto &column_index = input.column_indexes[position];
		state->search_column_ids.push_back(table.GetStorageIndex(column_index));
		state->search_types.push_back(GetColumnType(table, column_index));
		return state->search_column_ids.size() - 1;
	};
	bool text_is_output = false;
	for (auto position : state->output_columns) {
		if (is_score(position)) {
			state->search_output_columns.push_back(DConstants::INVALID_INDEX);
			continue;
		}
		auto search_position = add_search_column(position);
		state->search_output_columns.push_back(search_position);
		if (position == bind_data.text_column) {
			state->search_text_column = search_position;
			text_is_output = true;
		}
	}
	if (!text_is_output) {
		state->search_text_column = add_search_column(bind_data.text_column);
	}

	idx_t n_committed_batches = 0;
	if (bind_data.HasIndex()) {
		auto &attached = storage.GetAttached();
		if (attached.GetVacuumRebuildIndexThreshold() > 0 ||
		    StorageCompatibility::FromDatabase(attached).CanPersistRowIdGaps()) {
			state->vacuum_lock = DuckTransactionManager::Get(attached).SharedVacuumLock();
		}
		auto entry = FindIndex(context, table, bind_data.index_name);
		if (!entry) {
			throw CatalogException("ducknga: DUCKNGA index isn't found: <%s>",
			                       bind_data.index_name.GetIdentifierName());
		}
		{
			auto index = entry->GetReadHandle<DuckngaIndex>();
			auto *scores = state->needs_score ? &state->scores : nullptr;
			if (bind_data.limit.order == DuckngaSearchOrder::NONE) {
				SearchIndex(index, bind_data.query, state->row_ids, scores, DuckngaSearchLimit());
			} else {
				// Some of the first hits may be invisible to the
				// transaction. Search more hits until enough hits are
				// visible.
				auto limit = bind_data.limit;
				limit.limit = MaxValue<idx_t>(bind_data.limit.limit * 2, 64);
				while (true) {
					auto truncated = SearchIndex(index, bind_data.query, state->row_ids, scores, limit);
					if (!truncated) {
						break;
					}
					auto &transaction = DuckTransaction::Get(context, table.catalog);
					if (CountVisibleRows(context, transaction, storage, state->row_ids) >= bind_data.limit.limit) {
						break;
					}
					limit.limit *= 4;
				}
			}
		}

		for (auto position : state->output_columns) {
			if (is_score(position)) {
				state->committed_output_columns.push_back(DConstants::INVALID_INDEX);
				continue;
			}
			auto &column_index = input.column_indexes[position];
			state->committed_column_ids.push_back(table.GetStorageIndex(column_index));
			state->committed_types.push_back(GetColumnType(table, column_index));
			state->committed_output_columns.push_back(state->committed_column_ids.size() - 1);
		}
		state->committed_row_id_column = state->committed_column_ids.size();
		state->committed_column_ids.emplace_back(COLUMN_IDENTIFIER_ROW_ID);
		state->committed_types.emplace_back(LogicalType::ROW_TYPE);

		// Fetching a row is slow for compressed columns: it initializes a
		// segment scan per row. So rows are fetched only for few hits like
		// the ART index scan. Otherwise the committed rows are scanned and
		// filtered by the row IDs.
		auto scan_percentage = Settings::Get<IndexScanPercentageSetting>(context);
		auto scan_max_count = Settings::Get<IndexScanMaxCountSetting>(context);
		auto n_committed_rows = storage.GetTotalRows();
		auto max_fetch_count = MaxValue<idx_t>(
		    scan_max_count, LossyNumericCast<idx_t>(static_cast<double>(n_committed_rows) * scan_percentage));
		if (state->row_ids.size() > max_fetch_count && bind_data.limit.order == DuckngaSearchOrder::NONE) {
			state->mode = DuckngaScanMode::FILTER;
		} else {
			state->mode = DuckngaScanMode::FETCH;
			state->n_fetch_ranges = (state->row_ids.size() + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE;
			n_committed_batches = state->n_fetch_ranges;
		}
	} else {
		state->mode = DuckngaScanMode::SEARCH;
		state->committed_column_ids = state->search_column_ids;
		state->committed_types = state->search_types;
		state->committed_output_columns = state->search_output_columns;
	}

	// The committed rows and the local rows are handed out separately
	// because they read different columns. An empty current row group
	// means no rows.
	if (state->mode == DuckngaScanMode::FETCH) {
		state->committed_parallel_state.scan_state.current_row_group = nullptr;
	} else {
		storage.InitializeParallelScan(context, state->committed_parallel_state, input.column_indexes);
		state->committed_parallel_state.local_state.current_row_group = nullptr;
		// Each assignment has at least one row.
		n_committed_batches = storage.GetTotalRows() + 1;
	}
	state->local_batch_index_base = n_committed_batches;
	auto &local_storage = LocalStorage::Get(context, table.catalog);
	state->local_parallel_state.scan_state.current_row_group = nullptr;
	local_storage.InitializeParallelScan(storage, state->local_parallel_state.local_state);

	auto max_scan_threads = storage.MaxThreads(context);
	if (state->mode == DuckngaScanMode::FETCH) {
		state->max_threads = MaxValue<idx_t>(state->n_fetch_ranges, max_scan_threads);
	} else {
		state->max_threads = max_scan_threads;
	}
	return std::move(state);
}

//! Claims the next range of the row IDs.
bool ClaimFetchRange(DuckngaScanGlobalState &state, DuckngaScanLocalState &local_state) {
	auto range = state.next_fetch_range.fetch_add(1);
	if (range >= state.n_fetch_ranges) {
		return false;
	}
	local_state.batch_index = range;
	local_state.fetch_offset = range * STANDARD_VECTOR_SIZE;
	local_state.fetch_end = MinValue<idx_t>(local_state.fetch_offset + STANDARD_VECTOR_SIZE, state.row_ids.size());
	return true;
}

//! Claims the next row group of the committed rows.
bool ClaimCommittedRowGroup(ClientContext &context, DataTable &storage, DuckngaScanGlobalState &state,
                            DuckngaScanLocalState &local_state) {
	auto &scan_state = local_state.committed_scan_state;
	if (!storage.NextParallelScan(context, state.committed_parallel_state, scan_state).IsValid()) {
		return false;
	}
	local_state.batch_index = scan_state.table_state.batch_index;
	local_state.filter_offset = 0;
	return true;
}

//! Claims the next row group of the local rows.
bool ClaimLocalRowGroup(ClientContext &context, DataTable &storage, DuckngaScanGlobalState &state,
                        DuckngaScanLocalState &local_state) {
	auto &local_storage = LocalStorage::Get(context, storage.db);
	auto &scan_state = local_state.local_scan_state.local_state;
	if (!local_storage.NextParallelScan(context, storage, state.local_parallel_state.local_state, scan_state)
	         .IsValid()) {
		return false;
	}
	local_state.batch_index = state.local_batch_index_base + scan_state.batch_index;
	return true;
}

unique_ptr<LocalTableFunctionState> DuckngaScanInitLocal(ExecutionContext &context, TableFunctionInitInput &input,
                                                         GlobalTableFunctionState *global_state) {
	auto &state = global_state->Cast<DuckngaScanGlobalState>();
	auto &bind_data = input.bind_data->Cast<DuckngaScanBindData>();
	auto &storage = bind_data.table.GetStorage();
	auto local_state = make_uniq<DuckngaScanLocalState>(context.client);
	local_state->committed_scan_state.Initialize(state.committed_column_ids, context.client, nullptr);
	local_state->committed_chunk.Initialize(context.client, state.committed_types);
	local_state->local_scan_state.Initialize(state.search_column_ids, context.client, nullptr);
	local_state->search_chunk.Initialize(context.client, state.search_types);
	if (state.mode == DuckngaScanMode::FETCH) {
		local_state->committed_done = !ClaimFetchRange(state, *local_state);
	} else {
		local_state->committed_done = !ClaimCommittedRowGroup(context.client, storage, state, *local_state);
	}
	if (local_state->committed_done) {
		local_state->local_done = !ClaimLocalRowGroup(context.client, storage, state, *local_state);
	}
	return std::move(local_state);
}

//! Sets the output from chunk. columns are the positions of the output
//! columns in chunk. INVALID_INDEX is the score.
void SetOutput(DataChunk &chunk, const vector<idx_t> &columns, const vector<double> &scores, DataChunk &output) {
	auto count = chunk.size();
	for (idx_t i = 0; i < columns.size(); i++) {
		if (columns[i] == DConstants::INVALID_INDEX) {
			auto writer = FlatVector::Writer<double>(output.data[i], count);
			for (idx_t j = 0; j < count; j++) {
				writer.WriteValue(scores[j]);
			}
		} else {
			output.data[i].Reference(chunk.data[columns[i]]);
		}
	}
	output.CheckCardinality(count);
}

//! Searches chunk and keeps only the matched rows in it. Returns false
//! if no rows match.
bool SearchChunk(const DuckngaScanBindData &bind_data, const DuckngaScanGlobalState &state,
                 DuckngaScanLocalState &local_state, DataChunk &chunk) {
	if (!local_state.matcher) {
		local_state.matcher = make_uniq<GroongaChunkMatcher>(SCAN_FUNCTION_NAME, bind_data.query, bind_data.options);
	}
	SelectionVector selection(STANDARD_VECTOR_SIZE);
	auto *scores = state.needs_score ? &local_state.scores : nullptr;
	auto n_selected = local_state.matcher->Match(chunk.data[state.search_text_column], chunk.size(), selection, scores);
	if (n_selected == 0) {
		return false;
	}
	chunk.Slice(selection, n_selected);
	return true;
}

//! Processes the next chunk of the committed rows. Returns false when
//! the current unit of work is done.
bool ScanCommitted(ClientContext &context, const DuckngaScanBindData &bind_data, DuckngaScanGlobalState &state,
                   DuckngaScanLocalState &local_state, DataChunk &output) {
	auto &transaction = DuckTransaction::Get(context, bind_data.table.catalog);
	auto &storage = bind_data.table.GetStorage();
	auto &chunk = local_state.committed_chunk;
	switch (state.mode) {
	case DuckngaScanMode::FETCH: {
		while (local_state.fetch_offset < local_state.fetch_end) {
			auto start = local_state.fetch_offset;
			auto count = local_state.fetch_end - start;
			local_state.fetch_offset = local_state.fetch_end;
			Vector row_ids(LogicalType::ROW_TYPE, data_ptr_cast(state.row_ids.data() + start), count);
			chunk.Reset();
			// Rows that aren't visible to the transaction are skipped.
			storage.Fetch(transaction, chunk, state.committed_column_ids, row_ids, count, local_state.fetch_state);
			if (chunk.size() == 0) {
				continue;
			}
			local_state.scores.clear();
			if (state.needs_score) {
				auto i = start;
				for (auto entry : chunk.data[state.committed_row_id_column].Values<row_t>()) {
					while (state.row_ids[i] != entry.GetValue()) {
						i++;
					}
					local_state.scores.push_back(state.scores[i]);
				}
			}
			SetOutput(chunk, state.committed_output_columns, local_state.scores, output);
			return true;
		}
		return false;
	}
	case DuckngaScanMode::FILTER: {
		SelectionVector selection(STANDARD_VECTOR_SIZE);
		while (true) {
			chunk.Reset();
			// Rows that aren't visible to the transaction are skipped.
			if (!local_state.committed_scan_state.table_state.Scan(transaction, chunk)) {
				return false;
			}
			auto row_id_values = chunk.data[state.committed_row_id_column].Values<row_t>();
			if (chunk.size() == 0) {
				continue;
			}
			// Row IDs in a row group are ascending.
			auto &row_ids = state.row_ids;
			auto first_row_id = row_id_values[0].GetValue();
			if (local_state.filter_offset >= row_ids.size() || row_ids[local_state.filter_offset] < first_row_id) {
				local_state.filter_offset = NumericCast<idx_t>(
				    std::lower_bound(row_ids.begin(), row_ids.end(), first_row_id) - row_ids.begin());
			}
			local_state.scores.clear();
			idx_t n_selected = 0;
			auto &offset = local_state.filter_offset;
			for (auto entry : row_id_values) {
				auto row_id = entry.GetValue();
				while (offset < row_ids.size() && row_ids[offset] < row_id) {
					offset++;
				}
				if (offset < row_ids.size() && row_ids[offset] == row_id) {
					selection.set_index(n_selected++, entry.GetIndex());
					if (state.needs_score) {
						local_state.scores.push_back(state.scores[offset]);
					}
					offset++;
				}
			}
			if (n_selected == 0) {
				continue;
			}
			chunk.Slice(selection, n_selected);
			SetOutput(chunk, state.committed_output_columns, local_state.scores, output);
			return true;
		}
	}
	case DuckngaScanMode::SEARCH:
		while (true) {
			chunk.Reset();
			// Rows that aren't visible to the transaction are skipped.
			if (!local_state.committed_scan_state.table_state.Scan(transaction, chunk)) {
				return false;
			}
			if (chunk.size() == 0 || !SearchChunk(bind_data, state, local_state, chunk)) {
				continue;
			}
			SetOutput(chunk, state.committed_output_columns, local_state.scores, output);
			return true;
		}
	}
	return false;
}

//! Processes the next chunk of the local rows. Returns false when the
//! current row group is done.
bool ScanLocal(ClientContext &context, const DuckngaScanBindData &bind_data, const DuckngaScanGlobalState &state,
               DuckngaScanLocalState &local_state, DataChunk &output) {
	auto &transaction = DuckTransaction::Get(context, bind_data.table.catalog);
	auto &local_storage = LocalStorage::Get(transaction);
	auto &chunk = local_state.search_chunk;
	while (true) {
		chunk.Reset();
		local_storage.Scan(local_state.local_scan_state.local_state, state.search_column_ids, chunk);
		if (chunk.size() == 0) {
			return false;
		}
		if (!SearchChunk(bind_data, state, local_state, chunk)) {
			continue;
		}
		SetOutput(chunk, state.search_output_columns, local_state.scores, output);
		return true;
	}
}

void DuckngaScanExecute(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &bind_data = data.bind_data->Cast<DuckngaScanBindData>();
	auto &state = data.global_state->Cast<DuckngaScanGlobalState>();
	auto &local_state = data.local_state->Cast<DuckngaScanLocalState>();
	auto &storage = bind_data.table.GetStorage();
	while (!local_state.committed_done) {
		if (ScanCommitted(context, bind_data, state, local_state, output)) {
			return;
		}
		if (state.mode == DuckngaScanMode::FETCH) {
			local_state.committed_done = !ClaimFetchRange(state, local_state);
		} else {
			local_state.committed_done = !ClaimCommittedRowGroup(context, storage, state, local_state);
		}
		if (local_state.committed_done) {
			local_state.local_done = !ClaimLocalRowGroup(context, storage, state, local_state);
		}
	}
	while (!local_state.local_done) {
		if (ScanLocal(context, bind_data, state, local_state, output)) {
			return;
		}
		local_state.local_done = !ClaimLocalRowGroup(context, storage, state, local_state);
	}
	output.SetChildCardinality(0);
}

OperatorPartitionData DuckngaScanGetPartitionData(ClientContext &context, TableFunctionGetPartitionInput &input) {
	if (input.partition_info.RequiresPartitionColumns()) {
		throw InternalException("ducknga: %s: partition columns aren't supported", SCAN_FUNCTION_NAME);
	}
	return OperatorPartitionData(input.local_state->Cast<DuckngaScanLocalState>().batch_index);
}

optional_ptr<TableCatalogEntry> DuckngaScanGetTableEntry(optional_ptr<const FunctionData> bind_data) {
	return &bind_data->Cast<DuckngaScanBindData>().table;
}

void DuckngaScanDependency(LogicalDependencyList &entries, const FunctionData *bind_data) {
	entries.AddDependency(bind_data->Cast<DuckngaScanBindData>().table);
}

InsertionOrderPreservingMap<string> DuckngaScanToString(TableFunctionToStringInput &input) {
	auto &bind_data = input.bind_data->Cast<DuckngaScanBindData>();
	InsertionOrderPreservingMap<string> result;
	result["Table"] = bind_data.table.name.GetIdentifierName();
	if (bind_data.HasIndex()) {
		result["DUCKNGA Index"] = bind_data.index_name.GetIdentifierName();
	} else {
		result["DUCKNGA Index"] = "none";
	}
	result["Query"] = bind_data.query;
	switch (bind_data.limit.order) {
	case DuckngaSearchOrder::NONE:
		break;
	case DuckngaSearchOrder::ROW_ID:
		result["Limit"] = to_string(bind_data.limit.limit);
		break;
	case DuckngaSearchOrder::SCORE_DESCENDING:
		result["Limit"] = to_string(bind_data.limit.limit) + " (score DESC)";
		break;
	case DuckngaSearchOrder::SCORE_ASCENDING:
		result["Limit"] = to_string(bind_data.limit.limit) + " (score ASC)";
		break;
	}
	return result;
}

// Filters that aren't ducknga_query() for the index are evaluated by
// a filter above the scan because rows are fetched by row IDs.
bool DuckngaScanSupportsPushdownType(const FunctionData &bind_data, idx_t column_index) {
	return false;
}

virtual_column_map_t CreateVirtualColumns() {
	virtual_column_map_t result;
	result.insert(make_pair(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", LogicalType::ROW_TYPE)));
	result.insert(make_pair(SCORE_COLUMN_ID, TableColumn(SCORE_FUNCTION_NAME, LogicalType::DOUBLE)));
	return result;
}

virtual_column_map_t DuckngaScanGetVirtualColumns(ClientContext &context, optional_ptr<FunctionData> bind_data) {
	return CreateVirtualColumns();
}

TableFunction GetDuckngaScanFunction() {
	TableFunction function(SCAN_FUNCTION_NAME, {}, DuckngaScanExecute, nullptr, DuckngaScanInitGlobal,
	                       DuckngaScanInitLocal);
	function.get_table_entry = DuckngaScanGetTableEntry;
	function.dependency = DuckngaScanDependency;
	function.to_string = DuckngaScanToString;
	function.supports_pushdown_type = DuckngaScanSupportsPushdownType;
	function.get_virtual_columns = DuckngaScanGetVirtualColumns;
	function.get_partition_data = DuckngaScanGetPartitionData;
	function.projection_pushdown = true;
	function.filter_pushdown = true;
	function.filter_prune = true;
	return function;
}

bool IsSearchFunction(const BoundFunctionExpression &function) {
	auto &name = function.Function().GetName().GetIdentifierName();
	return name == DUCKNGA_QUERY_FUNCTION_NAME || name == DUCKNGA_MATCH_FUNCTION_NAME;
}

//! The query and the options of ducknga_query()/ducknga_match().
struct SearchCondition {
	string query;
	DuckngaTextOptions options;
};

//! Returns the bind data if expression is
//! ducknga_query(text_expression, QUERY) or
//! ducknga_match(text_expression, KEYWORD) with options.
optional_ptr<const DuckngaQueryBindData> MatchQuery(const Expression &expression, const Expression &text_expression,
                                                    const DuckngaTextOptions &options) {
	if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return nullptr;
	}
	auto &function = expression.Cast<BoundFunctionExpression>();
	if (!IsSearchFunction(function)) {
		return nullptr;
	}
	auto &arguments = function.GetChildren();
	if (arguments.empty() || !arguments[0]->Equals(text_expression) || !function.BindInfo()) {
		return nullptr;
	}
	auto &bind_info = function.BindInfo()->Cast<DuckngaQueryBindData>();
	if (bind_info.query_is_null) {
		return nullptr;
	}
	if (bind_info.options.GetTokenizer() != string(options.GetTokenizer()) ||
	    bind_info.options.GetNormalizer() != string(options.GetNormalizer())) {
		return nullptr;
	}
	return &bind_info;
}

//! Whether query can be combined with other queries by parentheses. A
//! query with pragma such as "*D+ ..." can't be combined because pragma
//! must be at the beginning. A blank query can't be in parentheses.
bool IsCombinableQuery(const string &query) {
	auto position = query.find_first_not_of(" \t\r\n");
	return position != string::npos && query[position] != '*' && !DuckngaIsBlankQuery(query);
}

//! Builds a Groonga query that is equivalent to expression if
//! expression consists of only search functions, AND and OR.
bool BuildCombinedQuery(const Expression &expression, const Expression &text_expression,
                        const DuckngaTextOptions &options, string &query) {
	if (auto matched = MatchQuery(expression, text_expression, options)) {
		if (!IsCombinableQuery(matched->query)) {
			return false;
		}
		query = "(" + matched->query + ")";
		return true;
	}
	const char *separator;
	switch (expression.GetExpressionType()) {
	case ExpressionType::CONJUNCTION_AND:
		separator = " ";
		break;
	case ExpressionType::CONJUNCTION_OR:
		separator = " OR ";
		break;
	default:
		return false;
	}
	string combined;
	for (auto &child : expression.Cast<BoundConjunctionExpression>().GetChildren()) {
		string child_query;
		if (!BuildCombinedQuery(*child, text_expression, options, child_query)) {
			return false;
		}
		if (!combined.empty()) {
			combined += separator;
		}
		combined += child_query;
	}
	query = "(" + combined + ")";
	return true;
}

//! Removes the parts of filter that can be searched with options and
//! returns whether something is removed. They are search functions and
//! AND/OR of them. If filter is AND, its children that can be searched
//! are removed. query is set to the Groonga query for the removed parts.
bool TakeQuery(ExpressionFilter &filter, const Expression &text_expression, const DuckngaTextOptions &options,
               string &query) {
	if (auto matched = MatchQuery(*filter.expr, text_expression, options)) {
		query = matched->query;
		filter.expr.reset();
		return true;
	}
	if (BuildCombinedQuery(*filter.expr, text_expression, options, query)) {
		filter.expr.reset();
		return true;
	}
	if (filter.expr->GetExpressionType() != ExpressionType::CONJUNCTION_AND) {
		return false;
	}
	auto &children = filter.expr->Cast<BoundConjunctionExpression>().GetChildrenMutable();
	idx_t n_taken = 0;
	vector<unique_ptr<Expression>> rest;
	string combined;
	for (auto &child : children) {
		string child_query;
		if (BuildCombinedQuery(*child, text_expression, options, child_query)) {
			if (!combined.empty()) {
				combined += ' ';
			}
			combined += child_query;
			n_taken++;
		} else {
			rest.push_back(std::move(child));
		}
	}
	if (n_taken == 0) {
		// Not combinable queries such as queries with pragma. Only one
		// of them is searched.
		for (auto it = rest.begin(); it != rest.end(); ++it) {
			if (auto matched = MatchQuery(**it, text_expression, options)) {
				query = matched->query;
				rest.erase(it);
				n_taken++;
				break;
			}
		}
		if (n_taken == 0) {
			children = std::move(rest);
			return false;
		}
	} else {
		query = std::move(combined);
	}
	if (rest.empty()) {
		filter.expr.reset();
	} else if (rest.size() == 1) {
		filter.expr = std::move(rest[0]);
	} else {
		children = std::move(rest);
	}
	return true;
}

//! Finds the first search function for the text expression in
//! expression and returns its options.
optional_ptr<const DuckngaQueryBindData> FindSearchFunction(const Expression &expression,
                                                            const Expression &text_expression) {
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &function = expression.Cast<BoundFunctionExpression>();
		auto &arguments = function.GetChildren();
		if (IsSearchFunction(function) && !arguments.empty() && arguments[0]->Equals(text_expression) &&
		    function.BindInfo()) {
			auto &bind_info = function.BindInfo()->Cast<DuckngaQueryBindData>();
			if (!bind_info.query_is_null) {
				return &bind_info;
			}
		}
	}
	optional_ptr<const DuckngaQueryBindData> found;
	ExpressionIterator::EnumerateChildren(expression, [&](const Expression &child) {
		if (!found) {
			found = FindSearchFunction(child, text_expression);
		}
	});
	return found;
}

void RewriteToScan(LogicalGet &get, DuckTableEntry &table, Identifier index_name, string query,
                   DuckngaTextOptions options, ProjectionIndex filter_index) {
	if (get.dynamic_filters) {
		// The scan doesn't use dynamic filters. The operator that sets
		// them still applies them.
		get.dynamic_filters = nullptr;
	}
	get.bind_data = make_uniq<DuckngaScanBindData>(table, std::move(index_name), std::move(query), std::move(options),
	                                               filter_index.GetIndex());
	get.function = BoundTableFunction(GetDuckngaScanFunction());
	get.virtual_columns = CreateVirtualColumns();
}

bool HasScoreColumn(const LogicalGet &get) {
	for (auto &column_index : get.GetColumnIds()) {
		if (column_index.GetPrimaryIndex() == SCORE_COLUMN_ID) {
			return true;
		}
	}
	return false;
}

//! Rewrites a table scan with ducknga_query()/ducknga_match() to a
//! DUCKNGA index scan. If ducknga_score() is needed but there is no
//! index, it's rewritten to a scan that searches each chunk.
//! Collects the column bindings that are referenced in plan.
void CollectReferencedBindings(const Expression &expression, column_binding_set_t &bindings) {
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		bindings.insert(expression.Cast<BoundColumnRefExpression>().Binding());
	}
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](const Expression &child) { CollectReferencedBindings(child, bindings); });
}

void CollectReferencedBindings(LogicalOperator &op, column_binding_set_t &bindings) {
	for (auto &child : op.children) {
		CollectReferencedBindings(*child, bindings);
	}
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](unique_ptr<Expression> *expression) { CollectReferencedBindings(**expression, bindings); });
}

//! The text column is read only for the search condition when nothing
//! references it. For example, SELECT count(*) ... WHERE
//! ducknga_query(content, '...') keeps content as the output of the
//! scan. The scan doesn't output it then, so the texts of the committed
//! rows aren't read. The row ID is the output if nothing else is.
void RemoveUnusedTextColumn(LogicalGet &get, ProjectionIndex text_index, const column_binding_set_t &referenced) {
	if (referenced.count(ColumnBinding(get.table_index, text_index)) > 0 ||
	    get.table_filters.TryGetFilterByColumnIndex(text_index)) {
		return;
	}
	vector<ProjectionIndex> projection_ids;
	if (get.projection_ids.empty()) {
		for (idx_t i = 0; i < get.GetColumnIds().size(); i++) {
			if (i != text_index.GetIndex()) {
				projection_ids.emplace_back(i);
			}
		}
	} else {
		for (auto &projection_id : get.projection_ids) {
			if (projection_id != text_index) {
				projection_ids.push_back(projection_id);
			}
		}
	}
	if (projection_ids.empty()) {
		projection_ids.push_back(get.AddColumnId(COLUMN_IDENTIFIER_ROW_ID));
	}
	get.projection_ids = std::move(projection_ids);
}

bool TryRewrite(ClientContext &context, LogicalGet &get, const column_binding_set_t &referenced) {
	if (get.function.GetName().GetIdentifierName() != "seq_scan") {
		return false;
	}
	auto needs_score = HasScoreColumn(get);
	if (!get.table_filters.HasFilters() || get.table_filters.HasMultiColumnFilters()) {
		if (needs_score) {
			throw InvalidInputException("%s(): %s() or %s() must be in AND conditions of WHERE", SCORE_FUNCTION_NAME,
			                            DUCKNGA_QUERY_FUNCTION_NAME, DUCKNGA_MATCH_FUNCTION_NAME);
		}
		return false;
	}
	auto table = get.GetTable();
	if (!table || !table->IsDuckTable()) {
		return false;
	}
	auto &duck_table = table->Cast<DuckTableEntry>();
	// The column in a single column table filter.
	BoundReferenceExpression text_expression(LogicalType::VARCHAR, 0ULL);
	// A filter for a column with an index is preferred. Without an index,
	// each chunk is searched only when ducknga_score() is needed.
	for (auto use_index : {true, false}) {
		if (!use_index && !needs_score) {
			return false;
		}
		for (auto &filter_entry : get.table_filters.ColumnFilters()) {
			auto &column_index = get.GetColumnIndex(filter_entry.GetIndex());
			if (column_index.IsVirtualColumn() || column_index.HasChildren()) {
				continue;
			}
			auto &table_filter = filter_entry.Filter();
			if (table_filter.filter_type != TableFilterType::EXPRESSION_FILTER) {
				continue;
			}
			auto &filter = table_filter.Cast<ExpressionFilter>();
			Identifier index_name;
			DuckngaTextOptions options;
			if (use_index) {
				auto entry = FindColumnIndex(context, duck_table, column_index.ToLogical());
				if (!entry) {
					continue;
				}
				auto index = entry->GetReadHandle<DuckngaIndex>();
				index_name = index->GetIndexName();
				options = index->GetOptions();
			} else {
				auto found = FindSearchFunction(*filter.expr, text_expression);
				if (!found) {
					continue;
				}
				options = found->options;
			}
			string query;
			if (!TakeQuery(filter, text_expression, options, query)) {
				continue;
			}
			auto filter_index = filter_entry.GetIndex();
			if (!filter.expr) {
				get.table_filters.RemoveFilterByColumnIndex(filter_index);
			}
			RewriteToScan(get, duck_table, std::move(index_name), std::move(query), std::move(options), filter_index);
			RemoveUnusedTextColumn(get, filter_index, referenced);
			return true;
		}
	}
	throw InvalidInputException("%s(): %s() or %s() must be in AND conditions of WHERE", SCORE_FUNCTION_NAME,
	                            DUCKNGA_QUERY_FUNCTION_NAME, DUCKNGA_MATCH_FUNCTION_NAME);
}

void DuckngaOptimizeRecursive(ClientContext &context, unique_ptr<LogicalOperator> &plan,
                              const column_binding_set_t &referenced) {
	for (auto &child : plan->children) {
		DuckngaOptimizeRecursive(context, child, referenced);
	}
	if (plan->type == LogicalOperatorType::LOGICAL_GET) {
		TryRewrite(context, plan->Cast<LogicalGet>(), referenced);
	}
}

//! Returns the ducknga_scan with an index below op through projections.
//! binding is changed to the binding in the scan.
optional_ptr<LogicalGet> FindScanBelow(LogicalOperator &op, optional_ptr<ColumnBinding> binding) {
	reference<LogicalOperator> current = *op.children[0];
	while (true) {
		auto &child = current.get();
		if (child.type == LogicalOperatorType::LOGICAL_PROJECTION) {
			auto &projection = child.Cast<LogicalProjection>();
			if (binding) {
				if (binding->table_index != projection.table_index) {
					return nullptr;
				}
				auto &expression = projection.expressions[binding->column_index.GetIndex()];
				if (expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					return nullptr;
				}
				*binding = expression->Cast<BoundColumnRefExpression>().Binding();
			}
			current = *child.children[0];
			continue;
		}
		if (child.type != LogicalOperatorType::LOGICAL_GET) {
			return nullptr;
		}
		auto &get = child.Cast<LogicalGet>();
		if (get.function.GetName().GetIdentifierName() != SCAN_FUNCTION_NAME ||
		    !get.bind_data->Cast<DuckngaScanBindData>().HasIndex()) {
			return nullptr;
		}
		// Rows filtered above the scan would make the limit too small.
		if (get.table_filters.HasFilters()) {
			return nullptr;
		}
		if (binding && binding->table_index != get.table_index) {
			return nullptr;
		}
		return &get;
	}
}

//! Pushes LIMIT and ORDER BY ducknga_score() LIMIT down to ducknga_scan
//! with an index. Only the first hits are converted to row IDs and read.
void PushDownLimit(unique_ptr<LogicalOperator> &op) {
	for (auto &child : op->children) {
		PushDownLimit(child);
	}
	optional_ptr<LogicalGet> get;
	DuckngaSearchLimit limit;
	if (op->type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &logical_limit = op->Cast<LogicalLimit>();
		if (logical_limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE) {
			return;
		}
		auto offset_type = logical_limit.offset_val.Type();
		if (offset_type != LimitNodeType::UNSET && offset_type != LimitNodeType::CONSTANT_VALUE) {
			return;
		}
		limit.order = DuckngaSearchOrder::ROW_ID;
		limit.limit = logical_limit.limit_val.GetConstantValue();
		if (offset_type == LimitNodeType::CONSTANT_VALUE) {
			limit.limit += logical_limit.offset_val.GetConstantValue();
		}
		get = FindScanBelow(*op, nullptr);
	} else if (op->type == LogicalOperatorType::LOGICAL_TOP_N) {
		auto &top_n = op->Cast<LogicalTopN>();
		// Ties with other sort keys aren't supported.
		if (top_n.orders.size() != 1) {
			return;
		}
		auto &order = top_n.orders[0];
		if (order.expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return;
		}
		ColumnBinding binding = order.expression->Cast<BoundColumnRefExpression>().Binding();
		get = FindScanBelow(*op, &binding);
		if (!get || get->GetColumnIds()[binding.column_index.GetIndex()].GetPrimaryIndex() != SCORE_COLUMN_ID) {
			return;
		}
		limit.order = order.type == OrderType::DESCENDING ? DuckngaSearchOrder::SCORE_DESCENDING
		                                                  : DuckngaSearchOrder::SCORE_ASCENDING;
		limit.limit = top_n.limit + top_n.offset;
	}
	if (!get || limit.limit == 0) {
		return;
	}
	auto &bind_data = get->bind_data.write().Cast<DuckngaScanBindData>();
	if (bind_data.limit.order != DuckngaSearchOrder::NONE) {
		return;
	}
	bind_data.limit = limit;
}

void DuckngaOptimize(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	column_binding_set_t referenced;
	CollectReferencedBindings(*plan, referenced);
	DuckngaOptimizeRecursive(input.context, plan, referenced);
	PushDownLimit(plan);
}

//===--------------------------------------------------------------------===//
// Before DuckDB's optimizers
//===--------------------------------------------------------------------===//

//! A column of a table scan.
struct ScanColumn {
	reference<LogicalGet> get;
	reference<DuckTableEntry> table;
	LogicalIndex column;
};

struct PreOptimizeState {
	ClientContext &context;
	//! The columns of table scans by their bindings.
	column_binding_map_t<ScanColumn> scan_columns;
	//! The table scans that have search functions.
	vector<reference<LogicalGet>> searched_gets;
	bool has_score = false;
};

void CollectScanColumns(PreOptimizeState &state, LogicalOperator &op) {
	for (auto &child : op.children) {
		CollectScanColumns(state, *child);
	}
	if (op.type != LogicalOperatorType::LOGICAL_GET) {
		return;
	}
	auto &get = op.Cast<LogicalGet>();
	if (get.function.GetName().GetIdentifierName() != "seq_scan") {
		return;
	}
	auto table = get.GetTable();
	if (!table || !table->IsDuckTable()) {
		return;
	}
	auto &column_ids = get.GetColumnIds();
	for (idx_t i = 0; i < column_ids.size(); i++) {
		auto &column_index = column_ids[i];
		if (column_index.IsVirtualColumn() || column_index.HasChildren()) {
			continue;
		}
		state.scan_columns.emplace(ColumnBinding(get.table_index, ProjectionIndex(i)),
		                           ScanColumn {get, table->Cast<DuckTableEntry>(), column_index.ToLogical()});
	}
}

//! Uses the options of the DUCKNGA index for search and snippet
//! functions without options.
void ApplyIndexOptions(PreOptimizeState &state, Expression &expression) {
	ExpressionIterator::EnumerateChildren(expression, [&](Expression &child) { ApplyIndexOptions(state, child); });
	if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return;
	}
	auto &function = expression.Cast<BoundFunctionExpression>();
	auto &name = function.Function().GetName().GetIdentifierName();
	if (name == SCORE_FUNCTION_NAME) {
		state.has_score = true;
		return;
	}
	auto is_search = IsSearchFunction(function);
	if (!is_search && name != SNIPPET_HTML_FUNCTION_NAME) {
		return;
	}
	auto &arguments = function.GetChildren();
	if (arguments.empty() || arguments[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	    !function.BindInfo()) {
		return;
	}
	auto &column_ref = arguments[0]->Cast<BoundColumnRefExpression>();
	if (column_ref.Depth() != 0) {
		return;
	}
	auto it = state.scan_columns.find(column_ref.Binding());
	if (it == state.scan_columns.end()) {
		return;
	}
	auto &scan_column = it->second;
	if (is_search) {
		auto &gets = state.searched_gets;
		auto found = std::find_if(gets.begin(), gets.end(), [&](const reference<LogicalGet> &get) {
			return &get.get() == &scan_column.get.get();
		});
		if (found == gets.end()) {
			gets.push_back(scan_column.get);
		}
	}
	auto &bind_info = function.BindInfoMutable().write().Cast<DuckngaQueryBindData>();
	if (bind_info.options_are_specified) {
		return;
	}
	auto entry = FindColumnIndex(state.context, scan_column.table.get(), scan_column.column);
	if (!entry) {
		return;
	}
	auto index = entry->GetReadHandle<DuckngaIndex>();
	bind_info.options = index->GetOptions();
}

void ApplyIndexOptionsRecursive(PreOptimizeState &state, LogicalOperator &op) {
	for (auto &child : op.children) {
		ApplyIndexOptionsRecursive(state, *child);
	}
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](unique_ptr<Expression> *child) { ApplyIndexOptions(state, **child); });
}

unique_ptr<BaseStatistics> ScoreAwareStatistics(ClientContext &context, TableFunctionGetStatisticsInput &input) {
	if (input.column_index.GetPrimaryIndex() == SCORE_COLUMN_ID) {
		return nullptr;
	}
	static const auto original = TableScanFunction::GetFunction().statistics_extended;
	return original(context, input);
}

bool ScoreAwareSupportsPushdownType(const FunctionData &bind_data, idx_t column_index) {
	if (column_index == SCORE_COLUMN_ID) {
		return false;
	}
	static const auto original = TableScanFunction::GetFunction().supports_pushdown_type;
	return !original || original(bind_data, column_index);
}

void ReplaceScore(unique_ptr<Expression> &expression, const ColumnBinding &binding) {
	if (expression->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	    expression->Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName() == SCORE_FUNCTION_NAME) {
		auto alias = expression->GetAlias();
		expression = make_uniq<BoundColumnRefExpression>(LogicalType::DOUBLE, binding);
		expression->SetAlias(alias);
		return;
	}
	ExpressionIterator::EnumerateChildren(*expression,
	                                      [&](unique_ptr<Expression> &child) { ReplaceScore(child, binding); });
}

bool HasScoreFunction(const Expression &expression) {
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	    expression.Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName() == SCORE_FUNCTION_NAME) {
		return true;
	}
	bool found = false;
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](const Expression &child) { found = found || HasScoreFunction(child); });
	return found;
}

void ReplaceScoreRecursive(LogicalOperator &op, const ColumnBinding &binding) {
	for (auto &child : op.children) {
		ReplaceScoreRecursive(*child, binding);
	}
	bool has_score = false;
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](unique_ptr<Expression> *child) { has_score = has_score || HasScoreFunction(**child); });
	if (!has_score) {
		return;
	}
	// The score column can be used only where the columns of the table
	// scan can be used. For example, it can't be used outside aggregate
	// functions with GROUP BY.
	bool reachable = false;
	for (auto &child : op.children) {
		for (auto &child_binding : child->GetColumnBindings()) {
			reachable = reachable || child_binding == binding;
		}
	}
	if (!reachable) {
		throw InvalidInputException("%s() can be used only where the columns of the table can be used",
		                            SCORE_FUNCTION_NAME);
	}
	LogicalOperatorVisitor::EnumerateExpressions(op,
	                                             [&](unique_ptr<Expression> *child) { ReplaceScore(*child, binding); });
}

void DuckngaPreOptimize(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	PreOptimizeState state {input.context};
	CollectScanColumns(state, *plan);
	ApplyIndexOptionsRecursive(state, *plan);
	if (!state.has_score) {
		return;
	}
	if (state.searched_gets.empty()) {
		throw InvalidInputException("%s(): %s() or %s() for a table column is needed", SCORE_FUNCTION_NAME,
		                            DUCKNGA_QUERY_FUNCTION_NAME, DUCKNGA_MATCH_FUNCTION_NAME);
	}
	if (state.searched_gets.size() > 1) {
		throw InvalidInputException("%s(): %s() and %s() for only one table can be used", SCORE_FUNCTION_NAME,
		                            DUCKNGA_QUERY_FUNCTION_NAME, DUCKNGA_MATCH_FUNCTION_NAME);
	}
	auto &get = state.searched_gets[0].get();
	get.virtual_columns[SCORE_COLUMN_ID] = TableColumn(SCORE_FUNCTION_NAME, LogicalType::DOUBLE);
	auto position = get.AddColumnId(SCORE_COLUMN_ID);
	// The score column is unknown to seq_scan. It's replaced with
	// ducknga_scan after DuckDB's optimizers.
	get.function.statistics_extended = ScoreAwareStatistics;
	get.function.supports_pushdown_type = ScoreAwareSupportsPushdownType;
	get.function.late_materialization = false;
	ReplaceScoreRecursive(*plan, ColumnBinding(get.table_index, position));
}

//===--------------------------------------------------------------------===//
// ducknga_score()
//===--------------------------------------------------------------------===//

void DuckngaScoreFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	throw InvalidInputException("%s(): %s() or %s() for a table column is needed", SCORE_FUNCTION_NAME,
	                            DUCKNGA_QUERY_FUNCTION_NAME, DUCKNGA_MATCH_FUNCTION_NAME);
}

} // namespace

void RegisterDuckngaIndexScan(ExtensionLoader &loader) {
	D_ASSERT(IsVirtualColumn(SCORE_COLUMN_ID) && SCORE_COLUMN_ID >= VIRTUAL_COLUMN_START);
	loader.RegisterFunction(GetDuckngaScanFunction());
	loader.RegisterFunction(ScalarFunction(SCORE_FUNCTION_NAME, {}, LogicalType::DOUBLE, DuckngaScoreFunction, nullptr,
	                                       nullptr, nullptr, LogicalType(LogicalTypeId::INVALID),
	                                       FunctionStability::CONSISTENT));
	OptimizerExtension optimizer;
	optimizer.pre_optimize_function = DuckngaPreOptimize;
	optimizer.optimize_function = DuckngaOptimize;
	OptimizerExtension::Register(loader.GetDatabaseInstance().config, std::move(optimizer));
}

} // namespace duckdb
