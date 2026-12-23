# Preserve flat public include names while grouping authored source by responsibility.
foreach(_area IN ITEMS core hardware models runtimes service media)
    file(GLOB _headers CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/${_area}/*.h")
    foreach(_header IN LISTS _headers)
        get_filename_component(_name "${_header}" NAME)
        if(DEFINED _iillm_header_${_name})
            message(FATAL_ERROR "Duplicate iiLocalLLM header basename: ${_name}")
        endif()
        set("_iillm_header_${_name}" "${_header}")
        # A flat Rpc.h shadows the Windows SDK's rpc.h on case-insensitive
        # filesystems. Keep that legacy build alias only on other platforms.
        if(WIN32 AND _name STREQUAL "Rpc.h")
            set(_legacy_rpc_alias "${CMAKE_CURRENT_BINARY_DIR}/include/Rpc.h")
            if(EXISTS "${_legacy_rpc_alias}" OR IS_SYMLINK "${_legacy_rpc_alias}")
                if(IS_SYMLINK "${_legacy_rpc_alias}")
                    message(FATAL_ERROR "Refusing to remove a symlink at the retired Rpc.h build alias")
                endif()
                file(READ "${_legacy_rpc_alias}" _legacy_rpc_content LIMIT 4096)
                set(_expected_rpc_content "#pragma once\n#include \"${_header}\"\n")
                if(NOT _legacy_rpc_content STREQUAL _expected_rpc_content)
                    message(FATAL_ERROR "Refusing to remove an unrecognized Rpc.h build alias")
                endif()
                file(REMOVE "${_legacy_rpc_alias}")
            endif()
            continue()
        endif()
        file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/include/${_name}"
            CONTENT "#pragma once\n#include \"${_header}\"\n")
    endforeach()
endforeach()

# The namespaced path is stable in both build trees and installed packages.
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/include/iiLocalLLM/Rpc.h"
    CONTENT "#pragma once\n#include \"${CMAKE_CURRENT_SOURCE_DIR}/src/service/Rpc.h\"\n")
