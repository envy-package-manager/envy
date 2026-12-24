# Helper utilities for patching third-party projects in-flight.  Each helper
# script rewrites fragile upstream build logic just enough to fit Envy’s
# monorepo layout without forking entire trees.  Keep the interventions
# narrowly scoped and idempotent so reconfiguration remains safe.

if(NOT DEFINED ENVY_PYTHON_LAUNCHER)
    if(WIN32)
        find_program(_envy_python_launcher py REQUIRED)
        set(ENVY_PYTHON_ARGS "-3" CACHE INTERNAL "Arguments passed to the Python launcher" FORCE)
    else()
        find_program(_envy_python_launcher python3 REQUIRED)
        set(ENVY_PYTHON_ARGS "" CACHE INTERNAL "Arguments passed to the Python interpreter" FORCE)
    endif()
    set(ENVY_PYTHON_LAUNCHER "${_envy_python_launcher}" CACHE INTERNAL "Python entrypoint for Envy CMake helpers" FORCE)
    unset(_envy_python_launcher)
endif()

function(envy_run_python script)
    if(NOT EXISTS "${script}")
        message(FATAL_ERROR "Python script '${script}' not found")
    endif()

    set(_envy_python_command "${ENVY_PYTHON_LAUNCHER}")
    if(ENVY_PYTHON_ARGS)
        list(APPEND _envy_python_command ${ENVY_PYTHON_ARGS})
    endif()
    list(APPEND _envy_python_command "${script}")
    if(ARGN)
        list(APPEND _envy_python_command ${ARGN})
    endif()

    execute_process(COMMAND ${_envy_python_command}
        COMMAND_ERROR_IS_FATAL ANY)

    unset(_envy_python_command)
endfunction()

# Patch libssh2’s top-level CMakeLists so it stops assuming it owns the
# superproject: bump the policy floor and pin CMAKE_SOURCE_DIR back to Envy.
function(envy_patch_libssh2 source_dir binary_dir)
    set(_source_dir_norm "${source_dir}")
    set(_binary_dir_norm "${binary_dir}")

    set(_stamp "${_binary_dir_norm}/envy_libssh2_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${_binary_dir_norm}/envy_patch_libssh2.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libssh2_patch.py.in")

    set(LIBSSH2_CMAKELISTS "${_source_dir_norm}/CMakeLists.txt")
    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(_source_dir_norm)
    unset(_binary_dir_norm)
endfunction()

# Rewrite libgit2’s SelectSSH helper to prefer our in-tree libssh2 target over
# pkg-config, keeping headers/libpaths consistent with the fetched dependency.
function(envy_patch_libgit2_select libgit2_source_dir libgit2_binary_dir libssh2_source_dir libssh2_binary_dir)
    set(_source_dir_norm "${libgit2_source_dir}")
    set(_binary_dir_norm "${libgit2_binary_dir}")

    set(_stamp "${_binary_dir_norm}/envy_libgit2_select_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${_binary_dir_norm}/envy_patch_libgit2_select.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libgit2_select_patch.py.in")

    set(SELECT_PATH "${_source_dir_norm}/cmake/SelectSSH.cmake")
    if(NOT EXISTS "${SELECT_PATH}")
        return()
    endif()

    set(LIBSSH2_SOURCE "${libssh2_source_dir}")
    set(LIBSSH2_BINARY "${libssh2_binary_dir}")
    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(_source_dir_norm)
    unset(_binary_dir_norm)
    unset(SELECT_PATH)
    unset(LIBSSH2_SOURCE)
    unset(LIBSSH2_BINARY)
endfunction()

# Fix libarchive feature probes that clobber POSIX types by injecting the
# right include context and trimming unsafe fallbacks.
function(envy_patch_libarchive_cmakelists source_dir binary_dir)
    set(_source_dir_norm "${source_dir}")
    set(_binary_dir_norm "${binary_dir}")

    set(_stamp "${_binary_dir_norm}/envy_libarchive_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${_binary_dir_norm}/envy_patch_libarchive.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libarchive_patch.py.in")

    set(LIBARCHIVE_CMAKELISTS "${_source_dir_norm}/CMakeLists.txt")
    set(LIBARCHIVE_SOURCE "${_source_dir_norm}/libarchive")
    if(NOT EXISTS "${LIBARCHIVE_CMAKELISTS}")
        return()
    endif()

    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(_source_dir_norm)
    unset(_binary_dir_norm)
    unset(LIBARCHIVE_CMAKELISTS)
    unset(LIBARCHIVE_SOURCE)
endfunction()

# Runs templates/<template>.py.in over one library's sources. The stamp beside them holds
# the configured script's hash, so a re-pin or an edited template patches afresh.
function(envy_patch_source source_dir template)
    get_filename_component(_tree "${source_dir}" NAME)
    set(_script "${CMAKE_BINARY_DIR}/_deps/patches/${_tree}-${template}.py")
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/${template}.py.in"
        "${_script}" @ONLY)
    file(SHA256 "${_script}" _hash)
    set(_stamp "${source_dir}/.envy-${template}.stamp")
    if(EXISTS "${_stamp}")
        file(READ "${_stamp}" _done)
        if(_done STREQUAL _hash)
            return()
        endif()
    endif()
    envy_run_python("${_script}")
    file(WRITE "${_stamp}" "${_hash}")
endfunction()

# Have libarchive verify what it reads, to the end, and read names and dates as given.
function(envy_patch_libarchive_read source_dir)
    set(LIBARCHIVE_SOURCE "${source_dir}/libarchive")
    envy_patch_source("${source_dir}" libarchive_read_patch)
endfunction()

# Have libgit2 use a proxy, or none, where curl would.
function(envy_patch_libgit2_proxy source_dir)
    set(LIBGIT2_SOURCE "${source_dir}/src")
    envy_patch_source("${source_dir}" libgit2_proxy_patch)
endfunction()

# Pin every aws-c-* configuration to the static release MSVC runtime, as envy builds.
function(envy_patch_aws_c_static_runtime aws_c_common_dir)
    set(AWS_CFLAGS_PATH "${aws_c_common_dir}/cmake/AwsCFlags.cmake")
    envy_patch_source("${aws_c_common_dir}" aws_c_static_runtime_patch)
endfunction()

# Align aws-c-common's AVX2 base64 encoder definition with its declaration; upstream's
# Base64url change left it a parameter short and GCC LTO warns (-Wlto-type-mismatch).
function(envy_patch_aws_c_base64_sig aws_c_common_dir)
    set(AWS_C_COMMON_ENCODING_AVX2 "${aws_c_common_dir}/source/arch/intel/encoding_avx2.c")
    envy_patch_source("${aws_c_common_dir}" aws_c_base64_sig_patch)
endfunction()

# Ensure s2n's feature probes include aws-lc headers instead of falling back to system
# OpenSSL when evaluating libcrypto capabilities.
function(envy_patch_s2n_feature_probes s2n_dir aws_lc_dir)
    set(S2N_CMAKELISTS "${s2n_dir}/CMakeLists.txt")
    set(AWS_LC_INCLUDE_DIR "${aws_lc_dir}/include")
    envy_patch_source("${s2n_dir}" s2n_feature_probe_patch)
endfunction()

# Remove -Wa,--noexecstack from aws-lc and s2n assembly builds to silence lto-wrapper
# warnings during TSAN+LTO linking. Each tree is patched and stamped on its own.
function(envy_patch_aws_noexecstack aws_lc_dir s2n_dir)
    set(AWS_LC_CRYPTO_CMAKELISTS "${aws_lc_dir}/crypto/CMakeLists.txt")
    envy_patch_source("${aws_lc_dir}" aws_lc_noexecstack_patch)
    set(S2N_CMAKELISTS "${s2n_dir}/CMakeLists.txt")
    envy_patch_source("${s2n_dir}" s2n_noexecstack_patch)
endfunction()

# Make libcurl’s pkg-config metadata reference the actual zlib target we
# build instead of the abstract ZLIB::ZLIB alias.
function(envy_patch_libcurl_cmakelists source_dir binary_dir zlib_target)
    set(_source_dir_norm "${source_dir}")
    set(_binary_dir_norm "${binary_dir}")

    set(_stamp "${_binary_dir_norm}/envy_libcurl_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${_binary_dir_norm}/envy_patch_libcurl.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libcurl_patch.py.in")

    set(LIBCURL_CMAKELISTS "${_source_dir_norm}/CMakeLists.txt")
    set(ENVY_ZLIB_TARGET "${zlib_target}")
    if(NOT EXISTS "${LIBCURL_CMAKELISTS}")
        return()
    endif()

    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(_source_dir_norm)
    unset(_binary_dir_norm)
    unset(LIBCURL_CMAKELISTS)
    unset(ENVY_ZLIB_TARGET)
endfunction()

# Ensure libgit2’s FindStatNsec handles glibc’s macro requirements without
# disturbing macOS headers by toggling the defines around the probe.
function(envy_patch_libgit2_nsec source_dir binary_dir)
    set(_source_dir_norm "${source_dir}")
    set(_binary_dir_norm "${binary_dir}")

    set(_stamp "${_binary_dir_norm}/envy_libgit2_nsec_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${_binary_dir_norm}/envy_patch_libgit2_nsec.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libgit2_nsec_patch.py.in")

    set(FIND_STAT_NSEC "${_source_dir_norm}/cmake/FindStatNsec.cmake")
    if(NOT EXISTS "${FIND_STAT_NSEC}")
        return()
    endif()

    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(_source_dir_norm)
    unset(_binary_dir_norm)
    unset(FIND_STAT_NSEC)
endfunction()

# Strip libssh2 install()/export() commands so FetchContent doesn’t try to
# publish its private artifacts into the parent install set.
function(envy_patch_libssh2_install source_dir binary_dir)
    set(_source_dir_norm "${source_dir}")
    set(_binary_dir_norm "${binary_dir}")

    set(_stamp "${_binary_dir_norm}/envy_libssh2_install_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${_binary_dir_norm}/envy_patch_libssh2_install.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libssh2_install_patch.py.in")

    set(LIBSSH2_SRC_CMAKELISTS "${_source_dir_norm}/src/CMakeLists.txt")
    if(NOT EXISTS "${LIBSSH2_SRC_CMAKELISTS}")
        return()
    endif()

    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(_source_dir_norm)
    unset(_binary_dir_norm)
    unset(LIBSSH2_SRC_CMAKELISTS)
endfunction()

# Patch libgit2's MSVC Release flags from /O2 (maximize speed) to /O1
# (minimize size).  libgit2's DefaultCFlags.cmake unconditionally replaces
# CMAKE_C_FLAGS_RELEASE, discarding our global size-optimization setting.
function(envy_patch_libgit2_cflags source_dir binary_dir)
    if(NOT MSVC)
        return()
    endif()

    set(_binary_dir_norm "${binary_dir}")

    set(_stamp "${_binary_dir_norm}/envy_libgit2_cflags_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${_binary_dir_norm}/envy_patch_libgit2_cflags.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libgit2_cflags_patch.py.in")

    set(LIBGIT2_DEFAULT_CFLAGS "${source_dir}/cmake/DefaultCFlags.cmake")
    if(NOT EXISTS "${LIBGIT2_DEFAULT_CFLAGS}")
        return()
    endif()

    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(_binary_dir_norm)
    unset(LIBGIT2_DEFAULT_CFLAGS)
endfunction()

# Lift libgit2's MAX_PATH cap on paths inside a repository (Windows only in effect): a
# nested submodule gitdir under the cache root needs more than 260 characters.
function(envy_patch_libgit2_longpaths source_dir binary_dir)
    set(_stamp "${binary_dir}/envy_libgit2_longpaths_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${binary_dir}/envy_patch_libgit2_longpaths.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libgit2_longpaths_patch.py.in")

    set(LIBGIT2_UTIL_DIR "${source_dir}/src/util")
    if(NOT EXISTS "${LIBGIT2_UTIL_DIR}/fs_path.c")
        message(FATAL_ERROR "libgit2 longpaths patch: ${LIBGIT2_UTIL_DIR}/fs_path.c not found")
    endif()

    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(LIBGIT2_UTIL_DIR)
endfunction()

# Make libgit2's https transports bound and report a failure as its socket stream does:
# WinHTTP (Windows) ignores the server timeouts; mbedTLS (elsewhere) relabels socket errors.
function(envy_patch_libgit2_https_transport source_dir binary_dir)
    set(_stamp "${binary_dir}/envy_libgit2_https_transport_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${binary_dir}/envy_patch_libgit2_https_transport.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libgit2_https_transport_patch.py.in")

    set(LIBGIT2_SRC_DIR "${source_dir}/src")
    foreach(_file IN ITEMS libgit2/transports/winhttp.c util/win32/error.c libgit2/streams/mbedtls.c)
        if(NOT EXISTS "${LIBGIT2_SRC_DIR}/${_file}")
            message(FATAL_ERROR "libgit2 https transport patch: ${LIBGIT2_SRC_DIR}/${_file} not found")
        endif()
    endforeach()

    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(_file)
    unset(LIBGIT2_SRC_DIR)
endfunction()

# Give libgit2's mbedTLS cipher list the 0 terminator mbedtls_ssl_conf_ciphersuites reads to.
function(envy_patch_libgit2_cipher_list source_dir binary_dir)
    set(_stamp "${binary_dir}/envy_libgit2_cipher_list_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${binary_dir}/envy_patch_libgit2_cipher_list.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libgit2_cipher_list_patch.py.in")

    set(LIBGIT2_MBEDTLS_STREAM "${source_dir}/src/libgit2/streams/mbedtls.c")
    if(NOT EXISTS "${LIBGIT2_MBEDTLS_STREAM}")
        message(FATAL_ERROR "libgit2 cipher list patch: ${LIBGIT2_MBEDTLS_STREAM} not found")
    endif()

    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(LIBGIT2_MBEDTLS_STREAM)
endfunction()

# Keep the build host's CA bundle path out of libgit2: envy configures certificates itself.
function(envy_patch_libgit2_cert_location source_dir binary_dir)
    set(_stamp "${binary_dir}/envy_libgit2_cert_location_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${binary_dir}/envy_patch_libgit2_cert_location.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libgit2_cert_location_patch.py.in")

    set(SELECT_HTTPS_PATH "${source_dir}/cmake/SelectHTTPSBackend.cmake")
    if(NOT EXISTS "${SELECT_HTTPS_PATH}")
        message(FATAL_ERROR "libgit2 cert location patch: ${SELECT_HTTPS_PATH} not found")
    endif()

    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(SELECT_HTTPS_PATH)
endfunction()

# Strip libgit2 install()/export() calls for the same reason—keep it scoped
# to Envy's build tree with no accidental installs.
function(envy_patch_libgit2_install source_dir binary_dir)
    set(_source_dir_norm "${source_dir}")
    set(_binary_dir_norm "${binary_dir}")

    set(_stamp "${_binary_dir_norm}/envy_libgit2_install_patch.stamp")
    if(EXISTS "${_stamp}")
        return()
    endif()

    set(_script "${_binary_dir_norm}/envy_patch_libgit2_install.py")
    set(_template "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/templates/libgit2_install_patch.py.in")

    set(LIBGIT2_LIBGIT2_CMAKELISTS "${_source_dir_norm}/src/libgit2/CMakeLists.txt")
    if(NOT EXISTS "${LIBGIT2_LIBGIT2_CMAKELISTS}")
        return()
    endif()

    configure_file("${_template}" "${_script}" @ONLY)

    envy_run_python("${_script}")

    file(REMOVE "${_script}")
    file(WRITE "${_stamp}" "patched\n")

    unset(_stamp)
    unset(_script)
    unset(_template)
    unset(_source_dir_norm)
    unset(_binary_dir_norm)
    unset(LIBGIT2_LIBGIT2_CMAKELISTS)
endfunction()
