# SPDX-License-Identifier: Apache-2.0
#
# Writes an SPDX 2.3 SBOM (JSON) for the source archive of a release:
#
#   cmake -DOUT=libkamak-<version>.spdx.json [-DARCHIVE=libkamak-<version>.tar.gz]
#         [-DCOMMIT=<sha>] [-DEPOCH=<seconds>] -P scripts/sbom.cmake
#
# It lists libkamak, the code bundled in third_party/ (from the table in third_party/README.md), the
# specification files in spec/ (from spec/VERSIONS) and the optional system libcurl. ARCHIVE adds
# the archive's file name and SHA-256. COMMIT defaults to HEAD, and the creation time to
# SOURCE_DATE_EPOCH, else EPOCH, else the commit time, so the same commit gives the same bytes.
cmake_minimum_required(VERSION 3.25)

if(NOT OUT)
  message(FATAL_ERROR "usage: cmake -DOUT=<file.spdx.json> [-DARCHIVE=<archive>] [-DCOMMIT=<sha>] [-DEPOCH=<seconds>] -P ${CMAKE_CURRENT_LIST_FILE}")
endif()
get_filename_component(_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# ---- Inputs ------------------------------------------------------------------

file(READ "${_root}/CMakeLists.txt" _cml)
if(NOT _cml MATCHES "project\\([^)]*VERSION ([0-9]+\\.[0-9]+\\.[0-9]+)")
  message(FATAL_ERROR "sbom: no project(VERSION) in CMakeLists.txt")
endif()
set(_version "${CMAKE_MATCH_1}")
if(NOT _cml MATCHES "HOMEPAGE_URL \"https://github.com/([A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+)\"")
  message(FATAL_ERROR "sbom: no GitHub HOMEPAGE_URL in CMakeLists.txt")
endif()
set(_repo "${CMAKE_MATCH_1}")

if(NOT COMMIT)
  execute_process(COMMAND git -C "${_root}" rev-parse HEAD
    OUTPUT_VARIABLE COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "sbom: not a git checkout; pass -DCOMMIT=<sha>")
  endif()
endif()
if(NOT COMMIT MATCHES "^[0-9a-f]+$")
  message(FATAL_ERROR "sbom: COMMIT is not a hexadecimal commit id: ${COMMIT}")
endif()

if(NOT DEFINED ENV{SOURCE_DATE_EPOCH} OR "$ENV{SOURCE_DATE_EPOCH}" STREQUAL "")
  if(NOT DEFINED EPOCH)
    execute_process(COMMAND git -C "${_root}" log -1 --format=%ct "${COMMIT}"
      OUTPUT_VARIABLE EPOCH OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR "sbom: cannot read the commit time; pass -DEPOCH=<seconds>")
    endif()
  endif()
  set(ENV{SOURCE_DATE_EPOCH} "${EPOCH}")
endif()
if(NOT "$ENV{SOURCE_DATE_EPOCH}" MATCHES "^[0-9]+$")
  message(FATAL_ERROR "sbom: the creation time is not a number of seconds: $ENV{SOURCE_DATE_EPOCH}")
endif()
# string(TIMESTAMP) uses SOURCE_DATE_EPOCH when it is set.
string(TIMESTAMP _created "%Y-%m-%dT%H:%M:%SZ" UTC)

# ---- JSON helpers ------------------------------------------------------------

# The values come from files in this repository, and none holds a control character. Arguments
# must not contain semicolons: CMake would split them.
function(_sbom_str out value)
  string(REPLACE "\\" "\\\\" value "${value}")
  string(REPLACE "\"" "\\\"" value "${value}")
  set(${out} "\"${value}\"" PARENT_SCOPE)
endfunction()

function(_sbom_check_license expr)
  if(NOT expr MATCHES "^[A-Za-z0-9.+-]+( (AND|OR) [A-Za-z0-9.+-]+)*$")
    message(FATAL_ERROR "sbom: not an SPDX licence expression: ${expr}")
  endif()
endfunction()

set(_packages "")
set(_relationships "")
set(_ids "SPDXRef-DOCUMENT")

# _sbom_package(<id> NAME <n> DOWNLOAD <url> LICENSE <concluded> [DECLARED <declared>]
#               [VERSION <v>] [PURL <purl>] [HOMEPAGE <url>] [PURPOSE <p>] [COPYRIGHT <text>]
#               [FILE_NAME <name>] [SHA256 <hex>] [COMMENT <text>])
function(_sbom_package id)
  cmake_parse_arguments(P "" "NAME;DOWNLOAD;LICENSE;DECLARED;VERSION;PURL;HOMEPAGE;PURPOSE;COPYRIGHT;FILE_NAME;SHA256;COMMENT" "" ${ARGN})
  if(NOT P_DECLARED)
    set(P_DECLARED "${P_LICENSE}")
  endif()
  if(NOT P_LICENSE STREQUAL "NOASSERTION")
    _sbom_check_license("${P_LICENSE}")
  endif()
  if(NOT P_DECLARED STREQUAL "NOASSERTION")
    _sbom_check_license("${P_DECLARED}")
  endif()
  set(i "      ")
  set(m "")
  _sbom_str(v "${P_NAME}")
  string(APPEND m "${i}\"name\": ${v},\n")
  string(APPEND m "${i}\"SPDXID\": \"${id}\",\n")
  if(P_VERSION)
    _sbom_str(v "${P_VERSION}")
    string(APPEND m "${i}\"versionInfo\": ${v},\n")
  endif()
  if(P_FILE_NAME)
    _sbom_str(v "${P_FILE_NAME}")
    string(APPEND m "${i}\"packageFileName\": ${v},\n")
  endif()
  if(P_PURPOSE)
    string(APPEND m "${i}\"primaryPackagePurpose\": \"${P_PURPOSE}\",\n")
  endif()
  _sbom_str(v "${P_DOWNLOAD}")
  string(APPEND m "${i}\"downloadLocation\": ${v},\n")
  if(P_HOMEPAGE)
    _sbom_str(v "${P_HOMEPAGE}")
    string(APPEND m "${i}\"homepage\": ${v},\n")
  endif()
  string(APPEND m "${i}\"filesAnalyzed\": false,\n")
  if(P_SHA256)
    string(APPEND m "${i}\"checksums\": [\n${i}  {\n${i}    \"algorithm\": \"SHA256\",\n")
    string(APPEND m "${i}    \"checksumValue\": \"${P_SHA256}\"\n${i}  }\n${i}],\n")
  endif()
  _sbom_str(v "${P_LICENSE}")
  string(APPEND m "${i}\"licenseConcluded\": ${v},\n")
  _sbom_str(v "${P_DECLARED}")
  string(APPEND m "${i}\"licenseDeclared\": ${v},\n")
  if(P_COPYRIGHT)
    _sbom_str(v "${P_COPYRIGHT}")
  else()
    set(v "\"NOASSERTION\"")
  endif()
  string(APPEND m "${i}\"copyrightText\": ${v},\n")
  if(P_COMMENT)
    _sbom_str(v "${P_COMMENT}")
    string(APPEND m "${i}\"comment\": ${v},\n")
  endif()
  if(P_PURL)
    _sbom_str(v "${P_PURL}")
    string(APPEND m "${i}\"externalRefs\": [\n${i}  {\n")
    string(APPEND m "${i}    \"referenceCategory\": \"PACKAGE-MANAGER\",\n")
    string(APPEND m "${i}    \"referenceType\": \"purl\",\n")
    string(APPEND m "${i}    \"referenceLocator\": ${v}\n${i}  }\n${i}],\n")
  endif()
  string(APPEND m "${i}\"supplier\": \"NOASSERTION\"\n")
  if(_packages)
    string(APPEND _packages ",\n")
  endif()
  string(APPEND _packages "    {\n${m}    }")
  set(_packages "${_packages}" PARENT_SCOPE)
  set(_ids "${_ids};${id}" PARENT_SCOPE)
endfunction()

function(_sbom_rel a type b)
  if(_relationships)
    string(APPEND _relationships ",\n")
  endif()
  string(APPEND _relationships "    {\n      \"spdxElementId\": \"${a}\",\n")
  string(APPEND _relationships "      \"relationshipType\": \"${type}\",\n")
  string(APPEND _relationships "      \"relatedSpdxElement\": \"${b}\"\n    }")
  set(_relationships "${_relationships}" PARENT_SCOPE)
endfunction()

# ---- libkamak ----------------------------------------------------------------

set(_self "SPDXRef-Package-libkamak")
set(_archive_args "")
if(ARCHIVE)
  if(NOT EXISTS "${ARCHIVE}")
    message(FATAL_ERROR "sbom: no such archive: ${ARCHIVE}")
  endif()
  get_filename_component(_archive_name "${ARCHIVE}" NAME)
  file(SHA256 "${ARCHIVE}" _archive_sha)
  set(_archive_args FILE_NAME "${_archive_name}" SHA256 "${_archive_sha}")
endif()
_sbom_package("${_self}"
  NAME libkamak VERSION "${_version}" PURPOSE SOURCE
  DOWNLOAD "git+https://github.com/${_repo}.git@${COMMIT}"
  HOMEPAGE "https://github.com/${_repo}"
  PURL "pkg:github/${_repo}@v${_version}"
  LICENSE "Apache-2.0 AND CC-BY-4.0 AND CC-BY-SA-4.0" DECLARED "Apache-2.0"
  COPYRIGHT "Copyright the libkamak contributors"
  COMMENT "Source archive. The code is Apache-2.0, the documentation CC-BY-4.0 and CODE_OF_CONDUCT.md CC-BY-SA-4.0 (see NOTICE). The bundled third-party code and specification files are listed as packages of their own."
  ${_archive_args})
_sbom_rel(SPDXRef-DOCUMENT DESCRIBES "${_self}")

# ---- third_party/ --------------------------------------------------------------

file(READ "${_root}/third_party/README.md" _tp)
string(REPLACE "\r" "" _tp "${_tp}")
# A row with a semicolon would be split as a CMake list, so it stops the match and fails below.
string(REGEX MATCHALL "\n\\| \\[[^\n;]*" _rows "${_tp}")
set(_count 0)
foreach(row IN LISTS _rows)
  if(NOT row MATCHES "^\n\\| \\[([^]]+)\\]\\(https://github.com/([A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+)\\) \\| ([^ |]+) \\| `([0-9a-f]+)` \\| ([^|]+) \\| ([^|]+) \\|$")
    message(FATAL_ERROR "sbom: cannot read this row of third_party/README.md:${row}")
  endif()
  set(name "${CMAKE_MATCH_1}")
  set(upstream "${CMAKE_MATCH_2}")
  set(version "${CMAKE_MATCH_3}")
  set(commit "${CMAKE_MATCH_4}")
  string(STRIP "${CMAKE_MATCH_5}" licence)
  string(STRIP "${CMAKE_MATCH_6}" used_by)
  string(LENGTH "${commit}" len)
  if(NOT len EQUAL 40)
    message(FATAL_ERROR "sbom: ${name}: the upstream commit is not a full commit id")
  endif()
  # "A or B (we use A)": declared A OR B, concluded A.
  if(licence MATCHES "^(.*) \\(we use ([^)]+)\\)$")
    set(concluded "${CMAKE_MATCH_2}")
    set(declared "${CMAKE_MATCH_1}")
  else()
    set(concluded "${licence}")
    set(declared "${licence}")
  endif()
  string(REPLACE " or " " OR " declared "${declared}")
  string(REPLACE " and " " AND " declared "${declared}")
  # A branch name is no version; the commit identifies the copy.
  if(NOT version MATCHES "^[0-9]")
    set(version "${commit}")
  endif()
  string(MAKE_C_IDENTIFIER "${name}" id)
  string(REPLACE "_" "-" id "SPDXRef-Package-${id}")
  if(used_by MATCHES "tests only")
    set(comment "Bundled in third_party/ and used by the tests only, not part of the library.")
  elseif(used_by MATCHES "^library")
    set(comment "Bundled in third_party/ and compiled into the ${used_by}.")
  else()
    message(FATAL_ERROR "sbom: ${name}: the \"Used by\" column names neither the library nor the tests")
  endif()
  if(name STREQUAL "yyjson")
    string(APPEND comment " KAMAK_USE_SYSTEM_YYJSON builds against an installed yyjson instead.")
  endif()
  _sbom_package("${id}"
    NAME "${name}" VERSION "${version}" PURPOSE SOURCE
    DOWNLOAD "git+https://github.com/${upstream}.git@${commit}"
    HOMEPAGE "https://github.com/${upstream}"
    PURL "pkg:github/${upstream}@${version}"
    LICENSE "${concluded}" DECLARED "${declared}"
    COMMENT "${comment}")
  _sbom_rel("${_self}" CONTAINS "${id}")
  if(used_by MATCHES "tests only")
    _sbom_rel("${id}" TEST_DEPENDENCY_OF "${_self}")
  endif()
  math(EXPR _count "${_count} + 1")
endforeach()
if(_count EQUAL 0)
  message(FATAL_ERROR "sbom: no components in third_party/README.md")
endif()

# The copy must be the version the table claims.
file(STRINGS "${_root}/third_party/yyjson/yyjson.h" _yy REGEX "^#define YYJSON_VERSION_STRING ")
if(NOT _yy MATCHES "\"([0-9.]+)\"")
  message(FATAL_ERROR "sbom: no YYJSON_VERSION_STRING in yyjson.h")
endif()
string(REPLACE "." "\\." _yy "${CMAKE_MATCH_1}")
if(NOT _tp MATCHES "\n\\| \\[yyjson\\]\\([^)]*\\) \\| ${_yy} \\|")
  message(FATAL_ERROR "sbom: third_party/README.md does not list yyjson at the version in yyjson.h (${CMAKE_MATCH_1})")
endif()

# ---- spec/ -------------------------------------------------------------------

file(STRINGS "${_root}/spec/VERSIONS" _spec_versions REGEX "^[a-z_]+=")
set(_spec_commit "")
set(_tasks_commit "")
foreach(line IN LISTS _spec_versions)
  string(STRIP "${line}" line)
  if(line MATCHES "^commit=([0-9a-f]+)$")
    set(_spec_commit "${CMAKE_MATCH_1}")
  elseif(line MATCHES "^ext_tasks_commit=([0-9a-f]+)$")
    set(_tasks_commit "${CMAKE_MATCH_1}")
  endif()
endforeach()
if(NOT _spec_commit OR NOT _tasks_commit)
  message(FATAL_ERROR "sbom: spec/VERSIONS lacks commit= or ext_tasks_commit=")
endif()
foreach(spec IN ITEMS
    "modelcontextprotocol|SPDXRef-Package-mcp-specification|${_spec_commit}|Apache-2.0 AND MIT|spec/, except spec/ext-tasks/"
    "ext-tasks|SPDXRef-Package-mcp-ext-tasks|${_tasks_commit}|Apache-2.0|spec/ext-tasks/")
  string(REPLACE "|" ";" spec "${spec}")
  list(GET spec 0 repo)
  list(GET spec 1 id)
  list(GET spec 2 commit)
  list(GET spec 3 licence)
  list(GET spec 4 where)
  _sbom_package("${id}"
    NAME "modelcontextprotocol/${repo}" VERSION "${commit}" PURPOSE OTHER
    DOWNLOAD "git+https://github.com/modelcontextprotocol/${repo}.git@${commit}"
    HOMEPAGE "https://github.com/modelcontextprotocol/${repo}"
    PURL "pkg:github/modelcontextprotocol/${repo}@${commit}"
    LICENSE "${licence}"
    COMMENT "Schema and example files in ${where}. The tests check messages against them. They are not compiled into the library.")
  _sbom_rel("${_self}" CONTAINS "${id}")
  _sbom_rel("${id}" TEST_DEPENDENCY_OF "${_self}")
endforeach()

# ---- libcurl -----------------------------------------------------------------

if(NOT _cml MATCHES "find_package\\(CURL ([0-9.]+) ")
  message(FATAL_ERROR "sbom: no minimum libcurl version in CMakeLists.txt")
endif()
set(_curl_min "${CMAKE_MATCH_1}")

_sbom_package(SPDXRef-Package-libcurl
  NAME libcurl PURPOSE LIBRARY DOWNLOAD NOASSERTION HOMEPAGE "https://curl.se/"
  LICENSE NOASSERTION DECLARED curl
  COMMENT "Not bundled. The Streamable HTTP client links the system libcurl, ${_curl_min} or later, when KAMAK_WITH_CURL finds it. Without it those functions return KAMAK_ERR_UNSUPPORTED.")
_sbom_rel(SPDXRef-Package-libcurl OPTIONAL_DEPENDENCY_OF "${_self}")

# ---- Document ----------------------------------------------------------------

_sbom_str(_ns "https://github.com/${_repo}/spdx/libkamak-${_version}-${COMMIT}")
set(_doc "{
  \"spdxVersion\": \"SPDX-2.3\",
  \"dataLicense\": \"CC0-1.0\",
  \"SPDXID\": \"SPDXRef-DOCUMENT\",
  \"name\": \"libkamak-${_version}\",
  \"documentNamespace\": ${_ns},
  \"creationInfo\": {
    \"created\": \"${_created}\",
    \"creators\": [
      \"Tool: libkamak-scripts-sbom.cmake\"
    ]
  },
  \"packages\": [
${_packages}
  ],
  \"relationships\": [
${_relationships}
  ]
}
")

# Parse it back: valid JSON, and every relationship names an element of the document.
string(JSON _n LENGTH "${_doc}" relationships)
math(EXPR _last "${_n} - 1")
foreach(k RANGE ${_last})
  foreach(member IN ITEMS spdxElementId relatedSpdxElement)
    string(JSON _el GET "${_doc}" relationships ${k} ${member})
    if(NOT _el IN_LIST _ids)
      message(FATAL_ERROR "sbom: relationship ${k} names an unknown element ${_el}")
    endif()
  endforeach()
endforeach()

file(WRITE "${OUT}" "${_doc}")
message(STATUS "sbom: wrote ${OUT}")
