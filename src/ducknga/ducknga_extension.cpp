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

/*
  This file is based on duckdb/extension-template:

  Copyright 2018-2025 Stichting DuckDB Foundation

  Permission is hereby granted, free of charge, to any person obtaining
  a copy of this software and associated documentation files (the
  "Software"), to deal in the Software without restriction, including
  without limitation the rights to use, copy, modify, merge, publish,
  distribute, sublicense, and/or sell copies of the Software, and to
  permit persons to whom the Software is furnished to do so, subject to
  the following conditions:

  The above copyright notice and this permission notice shall be
  included in all copies or substantial portions of the Software.

  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
  EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
  MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
  NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
  LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
  OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
  WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/

#define DUCKDB_EXTENSION_MAIN

#include "ducknga_extension.hpp"

#include "ducknga/index.hpp"
#include "ducknga/index_info_function.hpp"
#include "ducknga/index_scan.hpp"
#include "ducknga/query_function.hpp"
#include "ducknga/licenses.hpp"
#include "ducknga/snippet_html_function.hpp"

#include "duckdb/function/scalar_function.hpp"

#include <groonga.h>

#include <mutex>

namespace duckdb {

static void GroongaVersionFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
	ConstantVector::GetData<string_t>(result)[0] = StringVector::AddString(result, grn_get_version());
}

static void InitializeGroonga() {
	static std::once_flag flag;
	static grn_rc rc = GRN_SUCCESS;
	std::call_once(flag, [] { rc = grn_init(); });
	if (rc != GRN_SUCCESS) {
		throw IOException("failed to initialize Groonga");
	}
}

static void LoadInternal(ExtensionLoader &loader) {
	InitializeGroonga();
	loader.RegisterFunction(ScalarFunction("groonga_version", {}, LogicalType::VARCHAR, GroongaVersionFunction));
	RegisterDuckngaQueryFunction(loader);
	RegisterDuckngaSnippetHTMLFunction(loader);
	RegisterDuckngaIndexType(loader);
	RegisterDuckngaIndexInfoFunction(loader);
	RegisterDuckngaIndexScan(loader);
	RegisterDuckngaLicensesFunction(loader);
}

void DuckngaExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string DuckngaExtension::Name() {
	return "ducknga";
}

std::string DuckngaExtension::Version() const {
#ifdef EXT_VERSION_DUCKNGA
	return EXT_VERSION_DUCKNGA;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(ducknga, loader) {
	duckdb::LoadInternal(loader);
}
}
