# Copyright (C) 2026-2027  Sutou Kouhei <kou@clear-code.com>
#
# This library is free software; you can redistribute it and/or modify it under
# the terms of the GNU Lesser General Public License as published by the Free
# Software Foundation; either version 2.1 of the License, or (at your option)
# any later version.
#
# This library is distributed in the hope that it will be useful, but WITHOUT
# ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
# FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public License for more
# details.
#
# You should have received a copy of the GNU Lesser General Public License along
# with this library; if not, write to the Free Software Foundation, Inc., 51
# Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
#
# This file is based on duckdb/extension-template:
#
# Copyright 2018-2025 Stichting DuckDB Foundation
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

cmake_minimum_required(VERSION 3.5)

set(TARGET_NAME ducknga)

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})

set(CMAKE_CXX_STANDARD
    "17"
    CACHE STRING "C++ standard to enforce")
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include_directories(src/include)

# Groonga is linked statically with minimal dependencies.
set(GRN_EMBED ON)
set(GRN_WITH_BUNDLED_ONIGMO ON)
set(GRN_WITH_MRUBY OFF)
set(GRN_WITH_SIMSIMD OFF)
# MessagePack is required to store tokenizer options.
set(GRN_WITH_MESSAGE_PACK "bundled")
foreach(
  GRN_DEPENDENCY
  BASE64
  BFLOAT16
  BLOSC
  CURL
  FAISS
  H3
  JSONCONS
  KYTEA
  LIBEDIT
  LIBEVENT
  LIBSTEMMER
  LLAMA_CPP
  LZ4
  MECAB
  OPENZL
  RAPIDJSON
  ROARING_BITMAPS
  SIMDJSON
  USEARCH
  XSIMD
  XXHASH
  ZEROMQ
  ZLIB
  ZSTD)
  set(GRN_WITH_${GRN_DEPENDENCY} "no")
endforeach()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_subdirectory(vendor/groonga EXCLUDE_FROM_ALL)

include(cmake/ducknga_licenses.cmake)
ducknga_generate_licenses_source(
  "${CMAKE_CURRENT_BINARY_DIR}/ducknga_licenses_data.cpp")

set(EXTENSION_SOURCES
    src/ducknga/ducknga_extension.cpp
    src/ducknga/groonga_query_context.cpp
    src/ducknga/index.cpp
    src/ducknga/index_info_function.cpp
    src/ducknga/index_scan.cpp
    src/ducknga/index_storage.cpp
    src/ducknga/query_function.cpp
    src/ducknga/snippet_html_function.cpp
    src/ducknga/licenses_function.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/ducknga_licenses_data.cpp")

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

target_link_libraries(${EXTENSION_NAME} libgroonga)
target_link_libraries(${LOADABLE_EXTENSION_NAME} libgroonga)
