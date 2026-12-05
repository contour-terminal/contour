# Run with `cmake -P`: the decision on a system WAMR that may lack a wasm feature the extensions are
# compiled with (cmake/ContourWasmFeatures.cmake).
cmake_minimum_required(VERSION 3.25)
get_filename_component(_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
include("${_root}/cmake/ContourWasmFeatures.cmake")

function(expect_decision name results cpm choice messageRegex)
    set(CONTOUR_USE_CPM ${cpm})
    ContourWasmFeatures_Decide("${results}" actualChoice actualMessage)
    if(NOT actualChoice STREQUAL choice)
        message(FATAL_ERROR "${name}: expected '${choice}', got '${actualChoice}' (${actualMessage})")
    endif()
    if(NOT actualMessage MATCHES "${messageRegex}")
        message(FATAL_ERROR "${name}: message '${actualMessage}' does not match '${messageRegex}'")
    endif()
endfunction()

set(_all "bulk-memory=PASS;sign-extension=PASS;nontrapping-float-to-int=PASS;reference-types=PASS")
set(_no_sign "bulk-memory=PASS;sign-extension=FAIL;nontrapping-float-to-int=PASS;reference-types=PASS")
set(_no_bulk "bulk-memory=FAIL;sign-extension=PASS;nontrapping-float-to-int=PASS;reference-types=PASS")
set(_no_refs "bulk-memory=PASS;sign-extension=PASS;nontrapping-float-to-int=PASS;reference-types=FAIL")

# The row is the contract with the probe and the modules: four features, in this order.
if(NOT "${CONTOUR_WASM_REQUIRED_FEATURES}" STREQUAL "bulk-memory;sign-extension;nontrapping-float-to-int;reference-types")
    message(FATAL_ERROR "CONTOUR_WASM_REQUIRED_FEATURES changed: ${CONTOUR_WASM_REQUIRED_FEATURES}")
endif()

expect_decision("all pass, CPM on" "${_all}" ON system "^$")
expect_decision("all pass, CPM off" "${_all}" OFF system "^$")
expect_decision("sign-extension fails, CPM on" "${_no_sign}" ON source
    "^System WAMR rejected \\(lacks sign-extension\\); building WAMR from source instead\\.$")
set(_fatal_bulk "The system WAMR lacks bulk-memory, which the extensions are compiled with, and CONTOUR_USE_CPM is off, so WAMR cannot be built from source. Install a WAMR built with them, set CONTOUR_USE_CPM=ON, or configure with -DCONTOUR_EXTENSIONS=OFF.")
expect_decision("bulk-memory fails, CPM off" "${_no_bulk}" OFF fatal "^${_fatal_bulk}$")
expect_decision("a feature the probe did not report counts as failed" "bulk-memory=PASS;sign-extension=PASS;nontrapping-float-to-int=PASS" ON source
    "^System WAMR rejected \\(lacks reference-types\\); building WAMR from source instead\\.$")
expect_decision("a WAMR built without reference types is rejected" "${_no_refs}" ON source
    "^System WAMR rejected \\(lacks reference-types\\); building WAMR from source instead\\.$")
expect_decision("two failures are both named" "bulk-memory=FAIL;sign-extension=FAIL;nontrapping-float-to-int=PASS;reference-types=PASS" ON source
    "^System WAMR rejected \\(lacks bulk-memory, sign-extension\\); building WAMR from source instead\\.$")
expect_decision("no results at all" "" OFF fatal "^The system WAMR lacks bulk-memory, sign-extension, nontrapping-float-to-int, reference-types, which [^;]*$")

# The row is the single source: the header's modules list the same features in the same order, so the probe's
# bit i is the row's feature i.
file(STRINGS "${_root}/src/vtextension/wasm/WasmFeatureModules.hpp" _header_lines REGEX "\\.feature = \"")
set(_header_features "")
foreach(_line IN LISTS _header_lines)
    string(REGEX REPLACE ".*\\.feature = \"([^\"]+)\".*" "\\1" _name "${_line}")
    list(APPEND _header_features "${_name}")
endforeach()
if(NOT "${_header_features}" STREQUAL "${CONTOUR_WASM_REQUIRED_FEATURES}")
    message(FATAL_ERROR "WasmFeatureModules.hpp lists '${_header_features}', the row is '${CONTOUR_WASM_REQUIRED_FEATURES}'")
endif()

# Decoding what the probe did.
function(expect_decoded name compiled run results problem)
    ContourWasmFeatures_DecodeProbeExit("${compiled}" "${run}" actualResults actualProblem)
    if(NOT "${actualResults}" STREQUAL "${results}" OR NOT "${actualProblem}" STREQUAL "${problem}")
        message(FATAL_ERROR "${name}: got results '${actualResults}', problem '${actualProblem}'")
    endif()
endfunction()
expect_decoded("exit 0" TRUE 0 "${_all}" "")
expect_decoded("exit 1" TRUE 1 "bulk-memory=FAIL;sign-extension=PASS;nontrapping-float-to-int=PASS;reference-types=PASS" "")
expect_decoded("exit 2" TRUE 2 "${_no_sign}" "")
expect_decoded("exit 4" TRUE 4 "bulk-memory=PASS;sign-extension=PASS;nontrapping-float-to-int=FAIL;reference-types=PASS" "")
expect_decoded("exit 7" TRUE 7 "bulk-memory=FAIL;sign-extension=FAIL;nontrapping-float-to-int=FAIL;reference-types=PASS" "")
expect_decoded("exit 8" TRUE 8 "${_no_refs}" "")
expect_decoded("exit 15" TRUE 15 "bulk-memory=FAIL;sign-extension=FAIL;nontrapping-float-to-int=FAIL;reference-types=FAIL" "")
expect_decoded("exit 16 is past the row" TRUE 16 "" "the wasm feature probe exited with 16")
expect_decoded("sanitizer-style exit 66" TRUE 66 "" "the wasm feature probe exited with 66")
expect_decoded("exit 129" TRUE 129 "" "the wasm feature probe exited with 129")
expect_decoded("runtime did not come up" TRUE 128 "" "the runtime did not initialize in the wasm feature probe")
expect_decoded("did not compile" FALSE 0 "" "the wasm feature probe did not compile")
expect_decoded("did not run" TRUE "FAILED_TO_RUN" "" "the wasm feature probe did not run: FAILED_TO_RUN")
expect_decoded("crashed" TRUE "Segmentation fault" "" "the wasm feature probe did not run: Segmentation fault")

# A candidate the probe could not check is not used, and the message blames the probe.
function(expect_unusable cpm choice message)
    set(CONTOUR_USE_CPM ${cpm})
    ContourWasmFeatures_DecideUnusable("the wasm feature probe did not compile" actualChoice actualMessage)
    if(NOT actualChoice STREQUAL choice OR NOT actualMessage STREQUAL message)
        message(FATAL_ERROR "unusable (CPM ${cpm}): got '${actualChoice}' '${actualMessage}'")
    endif()
endfunction()
expect_unusable(ON source "System WAMR rejected (the wasm feature probe did not compile); building WAMR from source instead.")
expect_unusable(OFF fatal "The system WAMR could not be checked for the wasm features the extensions are compiled with: the wasm feature probe did not compile. CONTOUR_USE_CPM is off, so WAMR cannot be built from source. Install a WAMR that works, set CONTOUR_USE_CPM=ON, or configure with -DCONTOUR_EXTENSIONS=OFF.")
message(STATUS "WasmFeatures: ok")
