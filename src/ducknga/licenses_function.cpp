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

#include "ducknga/licenses.hpp"

#include "duckdb/function/table_function_input.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

namespace {

struct DuckngaLicensesState : public GlobalTableFunctionState {
	idx_t offset = 0;
};

unique_ptr<FunctionData> DuckngaLicensesBind(ClientContext &context, TableFunctionBindInput &input,
                                             vector<LogicalType> &return_types, vector<Identifier> &names) {
	names.emplace_back("name");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("version");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("license");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("text");
	return_types.emplace_back(LogicalType::VARCHAR);
	return nullptr;
}

unique_ptr<GlobalTableFunctionState> DuckngaLicensesInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<DuckngaLicensesState>();
}

Value OptionalString(const char *value) {
	if (value[0] == '\0') {
		return Value(LogicalType::VARCHAR);
	}
	return Value(value);
}

void DuckngaLicensesFunction(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.global_state->Cast<DuckngaLicensesState>();
	idx_t count = 0;
	while (state.offset < DUCKNGA_N_LICENSES && count < STANDARD_VECTOR_SIZE) {
		auto &license = DUCKNGA_LICENSES[state.offset];
		output.data[0].Append(Value(license.name));
		output.data[1].Append(OptionalString(license.version));
		output.data[2].Append(Value(license.license));
		output.data[3].Append(Value(string(reinterpret_cast<const char *>(license.text), license.text_size)));
		state.offset++;
		count++;
	}
}

} // namespace

void RegisterDuckngaLicensesFunction(ExtensionLoader &loader) {
	TableFunction function("ducknga_licenses", {}, DuckngaLicensesFunction, DuckngaLicensesBind, DuckngaLicensesInit);
	loader.RegisterFunction(function);
}

} // namespace duckdb
