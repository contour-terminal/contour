# The WebAssembly features the extensions Contour hosts are compiled with, and what to do about a runtime
# that lacks one. Runtime-neutral: the row and the decision below name no runtime, and a runtime's own
# probe (cmake/WasmFeatureProbe.cpp for WAMR) only supplies the per-feature results. A later runtime brings
# its own probe for the same row.
#
# The rustc and wasi-sdk toolchains emit these by default for wasm32-wasip1, so a runtime without them
# rejects the module at load, or traps in it, long after the build that picked it. reference-types is among
# them for a quieter reason: an indirect call's table index is spelled as a padded LEB128, which a runtime
# built without the feature (WAMR_BUILD_REF_TYPES=0) refuses, and so refuses nearly every Rust guest.
#
# Only WAMR is ever judged here: it is the runtime a system copy may stand in for. Wasmtime is a pinned
# prebuilt archive, never a system candidate, so it takes no decision; the test-time row
# (src/vtextension/wasm/WasmFeatures_test.cpp) runs the same modules on it through the extension host.

# One entry per feature, in the order cmake/WasmFeatureProbe.cpp reports them (its exit code carries the
# failures as the bit of an entry's index) and src/vtextension/wasm/WasmFeatureModules.hpp lists them.
set(CONTOUR_WASM_REQUIRED_FEATURES bulk-memory sign-extension nontrapping-float-to-int reference-types)

# ContourWasmFeatures_Decide(<probe-results> <out-choice> <out-message>)
#
# <probe-results> is a list of "<feature>=PASS" and "<feature>=FAIL" entries, one per feature of
# CONTOUR_WASM_REQUIRED_FEATURES; a feature it does not mention counts as failed. Sets <out-choice> to:
#   system  every feature passed: the candidate runtime is used;
#   source  one failed and CONTOUR_USE_CPM is on: the runtime is built from source instead;
#   fatal   one failed and CONTOUR_USE_CPM is off: there is no other runtime to use.
# <out-message> is empty for "system", else says which features were lacking.
function(ContourWasmFeatures_Decide probeResults outChoice outMessage)
    set(_missing "")
    foreach(_feature IN LISTS CONTOUR_WASM_REQUIRED_FEATURES)
        if(NOT "${_feature}=PASS" IN_LIST probeResults)
            list(APPEND _missing "${_feature}")
        endif()
    endforeach()
    list(JOIN _missing ", " _missing_text)
    if(NOT _missing)
        set(${outChoice} system PARENT_SCOPE)
        set(${outMessage} "" PARENT_SCOPE)
    elseif(CONTOUR_USE_CPM)
        set(${outChoice} source PARENT_SCOPE)
        set(${outMessage} "System WAMR rejected (lacks ${_missing_text}); building WAMR from source instead." PARENT_SCOPE)
    else()
        set(${outChoice} fatal PARENT_SCOPE)
        string(CONCAT _text
            "The system WAMR lacks ${_missing_text}, which the extensions are compiled with, and "
            "CONTOUR_USE_CPM is off, so WAMR cannot be built from source. Install a WAMR built with "
            "them, set CONTOUR_USE_CPM=ON, or configure with -DCONTOUR_EXTENSIONS=OFF.")
        set(${outMessage} "${_text}" PARENT_SCOPE)
    endif()
endfunction()

# ContourWasmFeatures_DecodeProbeExit(<compiled> <run-result> <out-results> <out-problem>)
#
# Turns what a runtime's probe did into the <probe-results> ContourWasmFeatures_Decide() takes. <compiled>
# is whether the probe built, <run-result> what try_run() reported of running it. The probe exits 0 when
# every feature ran, else with the bit of each failed feature's index in CONTOUR_WASM_REQUIRED_FEATURES set
# (bit 0 the first), and 128 when the runtime did not come up. Any other outcome (a probe that did not
# build or run, a crash, a sanitizer's exit code, a bit past the row) says nothing about the features:
# <out-results> is then empty and <out-problem> says what happened. <out-problem> is empty otherwise.
function(ContourWasmFeatures_DecodeProbeExit compiled runResult outResults outProblem)
    set(${outResults} "" PARENT_SCOPE)
    set(${outProblem} "" PARENT_SCOPE)
    list(LENGTH CONTOUR_WASM_REQUIRED_FEATURES _count)
    math(EXPR _limit "(1 << ${_count}) - 1")
    if(NOT compiled)
        set(${outProblem} "the wasm feature probe did not compile" PARENT_SCOPE)
    elseif(NOT "${runResult}" MATCHES "^[0-9]+$")
        set(${outProblem} "the wasm feature probe did not run: ${runResult}" PARENT_SCOPE)
    elseif(runResult EQUAL 128)
        set(${outProblem} "the runtime did not initialize in the wasm feature probe" PARENT_SCOPE)
    elseif(runResult GREATER _limit)
        set(${outProblem} "the wasm feature probe exited with ${runResult}" PARENT_SCOPE)
    else()
        set(_results "")
        set(_bit 1)
        foreach(_feature IN LISTS CONTOUR_WASM_REQUIRED_FEATURES)
            math(EXPR _failed "${runResult} & ${_bit}")
            if(_failed)
                list(APPEND _results "${_feature}=FAIL")
            else()
                list(APPEND _results "${_feature}=PASS")
            endif()
            math(EXPR _bit "${_bit} * 2")
        endforeach()
        set(${outResults} "${_results}" PARENT_SCOPE)
    endif()
endfunction()

# ContourWasmFeatures_DecideUnusable(<problem> <out-choice> <out-message>)
#
# The decision when the probe said nothing (see ContourWasmFeatures_DecodeProbeExit): a candidate that could
# not be verified is not used. Sets <out-choice> to "source" with CONTOUR_USE_CPM on, else "fatal"; the
# message blames the probe, not the runtime's features.
function(ContourWasmFeatures_DecideUnusable problem outChoice outMessage)
    if(CONTOUR_USE_CPM)
        set(${outChoice} source PARENT_SCOPE)
        set(${outMessage} "System WAMR rejected (${problem}); building WAMR from source instead." PARENT_SCOPE)
    else()
        set(${outChoice} fatal PARENT_SCOPE)
        string(CONCAT _text
            "The system WAMR could not be checked for the wasm features the extensions are compiled with: "
            "${problem}. CONTOUR_USE_CPM is off, so WAMR cannot be built from source. Install a WAMR "
            "that works, set CONTOUR_USE_CPM=ON, or configure with -DCONTOUR_EXTENSIONS=OFF.")
        set(${outMessage} "${_text}" PARENT_SCOPE)
    endif()
endfunction()
