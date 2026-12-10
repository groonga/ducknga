#!/usr/bin/env ruby
#
# Copyright (C) 2026  Sutou Kouhei <kou@clear-code.com>
#
# This library is free software; you can redistribute it and/or
# modify it under the terms of the GNU Lesser General Public
# License as published by the Free Software Foundation; either
# version 2.1 of the License, or (at your option) any later version.
#
# This library is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
# Lesser General Public License for more details.
#
# You should have received a copy of the GNU Lesser General Public
# License along with this library; if not, write to the Free Software
# Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA

# Collect the licenses of the components in ducknga.duckdb_extension.
#
# This updates licenses/. Run this after updating a submodule. The
# bundled msgpack-c is downloaded by CMake, so build ducknga once
# before running this.
#
# Usage: scripts/update_licenses.rb [BUILD_DIRECTORY]

require "open3"
require "pathname"

TOP = Pathname(__dir__).parent.expand_path
LICENSES = TOP + "licenses"
# Notices that aren't in any submodule.
STATIC_LICENSES = TOP + "scripts" + "licenses"
GROONGA = TOP + "vendor" + "groonga"
ONIGMO = GROONGA + "vendor" + "onigmo-source"
DUCKDB = TOP + "duckdb"

# DuckDB's bundled libraries that can be linked into a loadable
# extension: the ones that DuckDB's CMakeLists.txt builds or adds to
# the include path of DuckDB itself. The ones only for extensions or
# tests (brotli, lz4, snappy, thrift, parquet, catch, imdb) aren't
# included.
DUCKDB_THIRD_PARTIES = [
  ["concurrentqueue", "BSD-2-Clause OR BSL-1.0", ["LICENSE"]],
  ["fast_float", "MIT", ["LICENSE"]],
  ["fastpforlib", "Apache-2.0", ["LICENSE"]],
  ["fmt", "MIT", ["LICENSE"]],
  ["fsst", "MIT", ["LICENSE"]],
  ["httplib", "MIT", ["LICENSE"]],
  ["hyperloglog", "MIT", ["LICENSE"]],
  ["jaro_winkler", "MIT", ["LICENSE"]],
  ["jemalloc", "BSD-2-Clause", ["LICENSE"]],
  ["mbedtls", "Apache-2.0 OR GPL-2.0-or-later", ["LICENSE"]],
  ["miniz", "MIT", ["LICENSE"]],
  ["pcg", "MIT", ["LICENSE"]],
  ["pdqsort", "Zlib", ["LICENSE"]],
  ["re2", "BSD-3-Clause", ["LICENSE"]],
  ["ska_sort", "BSL-1.0", ["LICENSE"]],
  ["skiplist", "MIT", ["LICENSE"]],
  ["tdigest", "Apache-2.0", ["LICENSE", "NOTICES"]],
  ["utf8proc", "MIT and the Unicode data license", ["LICENSE"]],
  ["vergesort", "MIT", ["LICENSE"]],
  ["yyjson", "MIT", ["LICENSE"]],
  ["zstd", "BSD-3-Clause", ["LICENSE"]],
]

Component = Struct.new(:name, :version, :license, :description, :files)

def git_describe(path)
  output, status = Open3.capture2("git", "-C", path.to_s, "describe", "--tags")
  raise "failed to run git describe: #{path}" unless status.success?
  output.strip
end

def msgpack_c_version
  cmake_lists = (GROONGA + "CMakeLists.txt").read
  match = cmake_lists.match(/set\(GRN_MESSAGE_PACK_BUNDLED_VERSION "([^"]+)"\)/)
  raise "msgpack-c version isn't found in Groonga" unless match
  match[1]
end

def find_msgpack_c_source(build_directory)
  candidates = if build_directory
                 [Pathname(build_directory)]
               else
                 (TOP + "build").glob("*").sort
               end
  candidates.each do |candidate|
    source = candidate + "_deps" + "msgpack-c-src"
    return source if (source + "LICENSE_1_0.txt").exist?
  end
  raise "msgpack-c source isn't found. Build ducknga before running this."
end

msgpack_c = find_msgpack_c_source(ARGV[0])
duckdb_version = git_describe(DUCKDB).delete_prefix("v")

components = [
  Component.new("ducknga",
                "",
                "LGPL-2.1-or-later",
                "This extension",
                [TOP + "COPYING"]),
  Component.new("groonga",
                git_describe(GROONGA).delete_prefix("v"),
                "LGPL-2.1-or-later",
                "Full text search engine",
                [GROONGA + "COPYING"]),
  Component.new("onigmo",
                git_describe(ONIGMO).delete_prefix("Onigmo-"),
                "BSD-2-Clause",
                "Regular expression library bundled with Groonga",
                [ONIGMO + "COPYING"]),
  Component.new("msgpack-c",
                msgpack_c_version,
                "BSL-1.0",
                "MessagePack library bundled with Groonga",
                [msgpack_c + "COPYING", msgpack_c + "LICENSE_1_0.txt"]),
  Component.new("duckdb",
                duckdb_version,
                "MIT",
                "DuckDB itself is linked into loadable extensions",
                [DUCKDB + "LICENSE"]),
  Component.new("unicode",
                "",
                "Unicode-3.0",
                "Unicode data used for Groonga's NFKC tables " +
                "(lib/nfkc*.c, via ICU) and " +
                "Onigmo's case folding and property tables " +
                "(enc/unicode/casefold.h and name2ctype.h, Unicode 9.0.0)",
                [STATIC_LICENSES + "unicode.txt"]),
  Component.new("whatwg-html",
                "",
                "CC-BY-4.0",
                "Named character references in the HTML Standard used for " +
                "Groonga's NormalizerHTML",
                [STATIC_LICENSES + "whatwg-html.txt"]),
]
DUCKDB_THIRD_PARTIES.each do |name, license, files|
  directory = DUCKDB + "third_party" + name
  components << Component.new("duckdb/#{name}",
                              "",
                              license,
                              "Bundled with DuckDB #{duckdb_version}",
                              files.collect {|file| directory + file})
end

LICENSES.mkpath
LICENSES.glob("*.txt").each(&:delete)
rows = []
readme_rows = []
components.each do |component|
  file_name = "#{component.name.tr("/", "-")}.txt"
  text = component.files.collect(&:read).join("\n")
  (LICENSES + file_name).write(text)
  rows << [
    component.name,
    component.version,
    component.license,
    file_name,
  ].join("\t")
  version = component.version.empty? ? "-" : component.version
  readme_rows << "| #{component.name} | #{version} | #{component.license} | " +
                 "[#{file_name}](#{file_name}) | #{component.description} |"
end
(LICENSES + "components.tsv").write(["name\tversion\tlicense\tfile",
                                     *rows].join("\n") + "\n")
readme = [
  "# Licenses",
  "",
  "ducknga.duckdb_extension contains the following components. This",
  "directory is generated by scripts/update_licenses.rb. The same",
  "notices are embedded in the extension and available by",
  "`SELECT * FROM ducknga_licenses()`.",
  "",
  "| Name | Version | License | Text | Description |",
  "|---|---|---|---|---|",
  *readme_rows,
  "",
]
(LICENSES + "README.md").write(readme.join("\n"))
