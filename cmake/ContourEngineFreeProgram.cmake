# Refuses to configure a Contour that runs extensions elsewhere but links an engine itself.
#
# With CONTOUR_EXTENSION_HOST set to out-of-process, the contour executable (the GUI and `contour daemon`
# alike) runs every extension in contour-extension-host, so neither a WebAssembly runtime nor the host's own
# code has any business in it. scripts/check-wasm-runtime-containment.py (rule 6) reads the build files for a
# link that names one; this walks the graph CMake configured, so a link reached any other way fails as well.
# A generator expression is not evaluated, and so not followed.

## Fails the configure when `contour` links an engine, directly or through what it links, naming the chain.
function(_contour_check_engine_free_program)
    if(NOT CONTOUR_EXTENSION_HOST STREQUAL "out-of-process" OR NOT TARGET contour)
        return()
    endif()
    # A runtime, or any library of the extension host (vtextension_host, vtextension_host_sanitizer_options, ...).
    set(_engines "^(contour_wamr|contour_wasmtime|vtextension_host.*)$")
    set(_pending contour)
    set(_seen contour)
    set(_chain_contour contour)
    while(_pending)
        list(POP_FRONT _pending _target)
        string(MAKE_C_IDENTIFIER "${_target}" _target_key)
        get_target_property(_direct "${_target}" LINK_LIBRARIES)
        get_target_property(_interface "${_target}" INTERFACE_LINK_LIBRARIES)
        foreach(_library IN LISTS _direct _interface)
            # A generator expression, or the directory marker of a link made in another directory.
            if(_library MATCHES "^(\\$<|::@)" OR NOT TARGET "${_library}")
                continue()
            endif()
            get_target_property(_aliased "${_library}" ALIASED_TARGET)
            if(_aliased)
                set(_library "${_aliased}")
            endif()
            if(_library IN_LIST _seen)
                continue()
            endif()
            string(MAKE_C_IDENTIFIER "${_library}" _library_key)
            set(_chain_${_library_key} "${_chain_${_target_key}} -> ${_library}")
            if(_library MATCHES "${_engines}")
                message(FATAL_ERROR
                    "contour links ${_library} (${_chain_${_library_key}}), but CONTOUR_EXTENSION_HOST is "
                    "out-of-process: Contour runs extensions in contour-extension-host, never with an engine of "
                    "its own.")
            endif()
            list(APPEND _seen "${_library}")
            list(APPEND _pending "${_library}")
        endforeach()
    endwhile()
endfunction()

cmake_language(DEFER CALL _contour_check_engine_free_program)
