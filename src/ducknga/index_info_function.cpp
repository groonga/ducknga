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

#include "ducknga/index_info_function.hpp"

#include "ducknga/index.hpp"

#include "duckdb/function/table_function_input.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/storage/table/index_entry.hpp"
#include "duckdb/storage/table/table_index_list.hpp"

namespace duckdb {

namespace {

struct DuckngaIndexInfo {
	string catalog_name;
	string schema_name;
	string index_name;
	string table_name;
	string tokenizer;
	string normalizer;
	DuckngaIndexStats stats;
};

struct DuckngaIndexInfoState : public GlobalTableFunctionState {
	vector<DuckngaIndexInfo> infos;
	idx_t offset = 0;
};

unique_ptr<FunctionData> DuckngaIndexInfoBind(ClientContext &context, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	names.emplace_back("catalog_name");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("schema_name");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("index_name");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("table_name");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("tokenizer");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("normalizer");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("n_records");
	return_types.emplace_back(LogicalType::UBIGINT);
	names.emplace_back("n_terms");
	return_types.emplace_back(LogicalType::UBIGINT);
	return nullptr;
}

shared_ptr<IndexEntry> FindIndexEntry(ClientContext &context, IndexCatalogEntry &index_entry,
                                      TableCatalogEntry &table_entry) {
	for (auto &entry : DuckngaGetIndexEntries(context, table_entry.GetStorage())) {
		if (entry->GetName() == index_entry.name) {
			return entry;
		}
	}
	throw InternalException("ducknga: DUCKNGA index isn't found: <%s>", index_entry.name.GetIdentifierName());
}

unique_ptr<GlobalTableFunctionState> DuckngaIndexInfoInit(ClientContext &context, TableFunctionInitInput &input) {
	auto state = make_uniq<DuckngaIndexInfoState>();
	vector<reference<IndexCatalogEntry>> index_entries;
	for (auto &schema : Catalog::GetAllSchemas(context)) {
		schema.get().Scan(context, CatalogType::INDEX_ENTRY, [&](CatalogEntry &entry) {
			auto &index_entry = entry.Cast<IndexCatalogEntry>();
			if (index_entry.index_type == DuckngaIndex::TYPE_NAME) {
				index_entries.push_back(index_entry);
			}
		});
	}
	for (auto &index_entry_reference : index_entries) {
		auto &index_entry = index_entry_reference.get();
		auto &catalog = index_entry.schema.catalog;
		auto &table_entry = catalog.GetEntry<TableCatalogEntry>(
		    context, QualifiedName(catalog.GetName(), index_entry.GetSchemaName(), index_entry.GetTableName()));
		auto entry = FindIndexEntry(context, index_entry, table_entry);
		auto index = entry->GetReadHandle<DuckngaIndex>();
		state->infos.push_back({catalog.GetName().GetIdentifierName(), index_entry.GetSchemaName().GetIdentifierName(),
		                        index_entry.name.GetIdentifierName(), table_entry.name.GetIdentifierName(),
		                        index->GetOptions().GetTokenizer(), index->GetOptions().GetNormalizer(),
		                        index->GetStats()});
	}
	return std::move(state);
}

void DuckngaIndexInfoFunction(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<DuckngaIndexInfoState>();
	idx_t count = 0;
	while (state.offset < state.infos.size() && count < STANDARD_VECTOR_SIZE) {
		auto &info = state.infos[state.offset];
		output.data[0].Append(Value(info.catalog_name));
		output.data[1].Append(Value(info.schema_name));
		output.data[2].Append(Value(info.index_name));
		output.data[3].Append(Value(info.table_name));
		output.data[4].Append(Value(info.tokenizer));
		output.data[5].Append(Value(info.normalizer));
		output.data[6].Append(Value::UBIGINT(info.stats.n_records));
		output.data[7].Append(Value::UBIGINT(info.stats.n_terms));
		state.offset++;
		count++;
	}
}

} // namespace

void RegisterDuckngaIndexInfoFunction(ExtensionLoader &loader) {
	TableFunction function("ducknga_index_info", {}, DuckngaIndexInfoFunction, DuckngaIndexInfoBind,
	                       DuckngaIndexInfoInit);
	loader.RegisterFunction(function);
}

} // namespace duckdb
