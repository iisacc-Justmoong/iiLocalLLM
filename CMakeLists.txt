cmake_minimum_required(VERSION 3.24)
project(iiLocalLLM VERSION 0.56.1 LANGUAGES CXX)
include(./cmake/ModuleImports.cmake)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# File creation is owned by iiFileProvider.
find_package(iiFileProvider 0.11.1 CONFIG REQUIRED HINTS "$ENV{IIFILEPROVIDER_PREFIX}" "$ENV{HOME}/.local/SDK/iiFileProvider")

if(PROJECT_IS_TOP_LEVEL AND CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    if(DEFINED ENV{HOME})
        set(_user_home "$ENV{HOME}")
    elseif(DEFINED ENV{USERPROFILE})
        set(_user_home "$ENV{USERPROFILE}")
    else()
        message(FATAL_ERROR "Set CMAKE_INSTALL_PREFIX explicitly: no user home is available")
    endif()
    set(CMAKE_INSTALL_PREFIX "${_user_home}/.local/SDK/iiLocalLLM" CACHE PATH "Install prefix" FORCE)
endif()

find_package(iiSDKCore 0.20 CONFIG REQUIRED COMPONENTS Runtime)
find_package(iiJson 0.1.2 CONFIG REQUIRED)
find_package(iiNetwork 0.5 CONFIG REQUIRED)
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
find_package(ZLIB REQUIRED)
find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
find_package(Threads REQUIRED)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(CTest)
include(cmake/SourceHeaders.cmake)
include(cmake/TestWorkspace.cmake)
# Keep platform headers and the pinned HTTP server on the same Windows ABI.
if(WIN32)
    add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
if(BUILD_TESTING AND WIN32 AND MINGW)
    add_executable(iiLocalLLMWindowsThreadPowerTests tests/windows_thread_power.cpp)
    target_compile_features(iiLocalLLMWindowsThreadPowerTests PRIVATE cxx_std_23)
    iillm_test(iiLocalLLM.windows_thread_power iiLocalLLMWindowsThreadPowerTests)
endif()
file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/third_party/cpp-httplib/httplib.h" _httplib_sha256)
if(NOT _httplib_sha256 STREQUAL "5933c14b2d0f45212925ed18ca579841f5fce717f431fc20cec712423e905b10")
    message(FATAL_ERROR "Vendored cpp-httplib v0.54.1 checksum mismatch")
endif()

option(IILOCALLLM_WITH_LLAMA "Build the native llama.cpp runtime" ON)
set(IILOCALLLM_LLAMA_SOURCE_DIR "" CACHE PATH "Existing llama.cpp source checkout (optional)")
set(IILOCALLLM_TEST_GGUF "" CACHE FILEPATH "Local GGUF for optional real inference test")
set(IILOCALLLM_TEST_CHAT_GGUF "" CACHE FILEPATH "Pinned Qwen2.5 0.5B Q4_K_M GGUF for optional offline chat acceptance test")
set(IILOCALLLM_TEST_MLX_MODEL "" CACHE PATH "Local MLX model for optional real inference test")
set(IILOCALLLM_TEST_NEMOTRON_BOLT_GGUF "" CACHE FILEPATH "Local pruned Nemotron Bolt GGUF for native regression")
set(IILOCALLLM_MLX_PYTHON "python3" CACHE STRING "Python interpreter containing mlx-lm")

# Transformers 5 scans all model sources to build static import metadata. Build
# that exact metadata once for managed MLX environments, outside request paths.
if(BUILD_TESTING AND IILOCALLLM_TEST_MLX_MODEL)
    add_custom_target(iiLocalLLMMLXImportIndex ALL
        COMMAND "${IILOCALLLM_MLX_PYTHON}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/prepare_mlx_import_index.py" --if-venv
        VERBATIM)
endif()

# Official mlx-lm sampling helpers: dcbcf786c0cf56f9a12fabe9468c887781431ae2 (MIT).
file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/src/runtimes/mlx_sample_utils.py" _mlx_sampler_sha)
if(NOT _mlx_sampler_sha STREQUAL "c93c1eef794725f9f7ce77b6212f61eb6d0fe17b9cd87c06cec6470ee12b07f2")
    message(FATAL_ERROR "Pinned MLX sampler checksum mismatch")
endif()

# Embed the exact catalog inputs. Hosts and SDK consumers do not have to
# locate a source checkout, unpack sidecar files or register global resources.
set(_catalog_cpp "${CMAKE_CURRENT_BINARY_DIR}/CatalogBytes.cpp")
add_custom_command(OUTPUT "${_catalog_cpp}"
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_catalog.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/catalog" "${_catalog_cpp}"
    DEPENDS tools/embed_catalog.py catalog/registry.json catalog/parameters.json
    VERBATIM)
add_library(iiLocalLLM SHARED "${_catalog_cpp}" src/core/CatalogBytes.h src/core/iiLocalLLM.h src/core/iiLocalLLM.cpp
    src/core/Types.h src/core/Types.cpp src/core/Parameters.h src/core/Parameters.cpp src/hardware/Hardware.h src/hardware/Hardware.cpp src/hardware/Memory.h src/hardware/Memory.cpp src/runtimes/Runtime.h src/service/Service.h src/service/Service.cpp src/service/LocalIpcServer.h src/service/LocalIpcServer.cpp src/service/IpcClient.cpp
    src/models/ModelManifest.h src/models/ModelManifest.cpp src/models/ModelCatalog.h src/models/ModelCatalog.cpp src/models/ModelInfo.h src/service/HttpApiServer.h src/service/HttpApiServer.cpp
    src/service/Scheduler.h src/service/Scheduler.cpp
    src/service/Conversation.h src/service/Conversation.cpp
    src/service/Managers.h src/service/Managers.cpp
    src/service/ModelManager.h src/service/ModelManager.cpp
    src/service/ModelResidencyManager.h src/service/ModelResidencyManager.cpp
    src/service/ModelRegistry.h src/service/ModelRegistry.cpp src/models/ModelPull.h
    src/runtimes/LlamaRuntime.cpp src/runtimes/MlxRuntime.cpp)
target_sources(iiLocalLLM PRIVATE src/media/MediaContent.cpp src/media/MediaContent.h src/media/Multimodal.h)
add_library(iiLocalLLM::iiLocalLLM ALIAS iiLocalLLM)
target_compile_features(iiLocalLLM PUBLIC cxx_std_23)
target_compile_definitions(iiLocalLLM PRIVATE IILOCALLLM_BUILDING_LIBRARY)
if(WIN32)
    target_compile_definitions(iiLocalLLM PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
target_link_libraries(iiLocalLLM PUBLIC iiFileProvider::iiFileProvider iiSDKCore::Runtime iiJson::iiJson PRIVATE iiNetwork::iiNetwork CURL::libcurl Threads::Threads ZLIB::ZLIB OpenSSL::Crypto ${CMAKE_DL_LIBS})
if(WIN32)
    target_link_libraries(iiLocalLLM PRIVATE ws2_32)
endif()
if(APPLE)
    enable_language(OBJC OBJCXX)
    target_sources(iiLocalLLM PRIVATE src/hardware/Apple.mm)
    set_source_files_properties(src/hardware/Apple.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    set_target_properties(iiLocalLLM PROPERTIES OBJCXX_STANDARD 23 OBJCXX_STANDARD_REQUIRED YES)
    target_link_libraries(iiLocalLLM PRIVATE "-framework Metal" "-framework Foundation")
else()
    target_sources(iiLocalLLM PRIVATE src/hardware/Platform.cpp)
    if(WIN32)
        target_link_libraries(iiLocalLLM PRIVATE dxgi)
    endif()
endif()
target_include_directories(iiLocalLLM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/cpp-httplib")
target_include_directories(iiLocalLLM PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src> $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
set_target_properties(iiLocalLLM PROPERTIES
    CXX_EXTENSIONS OFF
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
    INSTALL_RPATH_USE_LINK_PATH TRUE
)

if(IILOCALLLM_WITH_LLAMA)
    include(cmake/Llama.cmake)
    target_compile_definitions(iiLocalLLM PRIVATE IILOCALLLM_WITH_LLAMA)
    target_link_libraries(iiLocalLLM PRIVATE llama-common mtmd vendor::stb)
endif()

add_executable(iiLocalLLMService tools/service_main.cpp)
add_executable(iiLocalLLMD tools/service_main.cpp)
add_executable(iillm tools/client_main.cpp)
set(_versioned_entrypoints iillm iiLocalLLMD iiLocalLLMService)
target_compile_features(iillm PRIVATE cxx_std_23)
target_link_libraries(iillm PRIVATE iiLocalLLM::iiLocalLLM)
set_target_properties(iillm PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE)
set_target_properties(iiLocalLLMService PROPERTIES OUTPUT_NAME iilocal-llm-service INSTALL_RPATH_USE_LINK_PATH TRUE)
if(APPLE)
    set_target_properties(iiLocalLLMService PROPERTIES INSTALL_RPATH "@loader_path/../${CMAKE_INSTALL_LIBDIR}")
elseif(UNIX)
    set_target_properties(iiLocalLLMService PROPERTIES INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
endif()
target_link_libraries(iiLocalLLMService PRIVATE iiLocalLLM::iiLocalLLM)
target_link_libraries(iiLocalLLMD PRIVATE iiLocalLLM::iiLocalLLM)
get_target_property(_daemon_rpath iiLocalLLMService INSTALL_RPATH)
set_target_properties(iiLocalLLMD PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE INSTALL_RPATH "${_daemon_rpath}")
foreach(_entrypoint IN LISTS _versioned_entrypoints)
    target_compile_definitions(${_entrypoint} PRIVATE IILOCALLLM_APP_VERSION="${PROJECT_VERSION}")
endforeach()
if(BUILD_TESTING)
    if(WIN32)
        # Both include orders must resolve the Windows RPC header and this
        # module's separately namespaced RPC contract in the same consumer.
        add_library(iiLocalLLMWindowsRpcHeaderInterop OBJECT
            tests/rpc_header_consumer/src/windows_first.cpp
            tests/rpc_header_consumer/src/module_first.cpp)
        target_compile_features(iiLocalLLMWindowsRpcHeaderInterop PRIVATE cxx_std_23)
        target_link_libraries(iiLocalLLMWindowsRpcHeaderInterop PRIVATE iiLocalLLM::iiLocalLLM)
    endif()
    add_test(NAME iiLocalLLM.source_layout COMMAND ${CMAKE_COMMAND} -DSOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR} -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/source_layout.cmake)
    if((IILOCALLLM_WITH_LLAMA AND IILOCALLLM_TEST_GGUF) OR IILOCALLLM_TEST_MLX_MODEL)
        set(_iillm_expect_inference ON)
    else()
        set(_iillm_expect_inference OFF)
    endif()
    add_test(NAME iiLocalLLM.default_targets COMMAND ${CMAKE_COMMAND}
        "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}" "-DEXPECT_INFERENCE=${_iillm_expect_inference}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/default_targets.cmake")
    add_executable(iiLocalLLMToolTemplateTests tests/tool_template_tests.cpp)
    target_compile_features(iiLocalLLMToolTemplateTests PRIVATE cxx_std_23)
    target_include_directories(iiLocalLLMToolTemplateTests PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/include")
    iillm_test(iiLocalLLM.tool_template_contract iiLocalLLMToolTemplateTests)
    add_executable(iiLocalLLMToolTurnTests tests/tool_turn_tests.cpp)
    target_compile_features(iiLocalLLMToolTurnTests PRIVATE cxx_std_23)
    target_include_directories(iiLocalLLMToolTurnTests PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/include")
    target_link_libraries(iiLocalLLMToolTurnTests PRIVATE iiLocalLLM::iiLocalLLM)
    iillm_test(iiLocalLLM.tool_turn_contract iiLocalLLMToolTurnTests)
    add_executable(iiLocalLLMModelDigestTests tests/model_digest_tests.cpp)
    target_compile_features(iiLocalLLMModelDigestTests PRIVATE cxx_std_23)
    target_include_directories(iiLocalLLMModelDigestTests PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/include")
    target_link_libraries(iiLocalLLMModelDigestTests PRIVATE iiLocalLLM::iiLocalLLM OpenSSL::Crypto)
    iillm_test(iiLocalLLM.model_digest iiLocalLLMModelDigestTests)
    add_executable(iiLocalLLMMemoryHeaderInteropTests tests/memory_header_interop.cpp)
    target_link_libraries(iiLocalLLMMemoryHeaderInteropTests PRIVATE iiLocalLLM::iiLocalLLM)
    iillm_test(iiLocalLLM.MemoryHeaderInterop iiLocalLLMMemoryHeaderInteropTests)
    if(IILOCALLLM_WITH_LLAMA)
        if(WIN32)
            get_target_property(_mtmd_dir mtmd SOURCE_DIR)
            get_source_file_property(_mtmd_audio_definitions "${_mtmd_dir}/mtmd-audio.cpp"
                TARGET_DIRECTORY mtmd COMPILE_DEFINITIONS)
        endif()
        add_test(NAME iiLocalLLM.llama_source_layout COMMAND ${CMAKE_COMMAND}
            "-DSOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DBUILD_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
            "-DLLAMA_SOURCE=$<TARGET_PROPERTY:llama,SOURCE_DIR>"
            "-DWINDOWS_TARGET=${WIN32}"
            "-DMTMD_AUDIO_DEFINITIONS=${_mtmd_audio_definitions}"
            "-DLLAMA_OVERRIDE=${IILOCALLLM_LLAMA_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/llama_source_layout.cmake")
        get_target_property(_llama_common_source_dir llama-common SOURCE_DIR)
        add_executable(iiLocalLLMLlamaMemoryTests tests/llama_memory_tests.cpp)
        target_link_libraries(iiLocalLLMLlamaMemoryTests PRIVATE iiLocalLLM::iiLocalLLM llama)
        target_include_directories(iiLocalLLMLlamaMemoryTests PRIVATE "${_llama_common_source_dir}/../src")
        if(APPLE AND CMAKE_SYSTEM_NAME STREQUAL "Darwin")
            add_library(iiLocalLLMLlamaMmapProbe SHARED EXCLUDE_FROM_ALL tests/llama_mmap_probe.cpp)
            add_dependencies(iiLocalLLMLlamaMemoryTests iiLocalLLMLlamaMmapProbe)
            target_compile_definitions(iiLocalLLMLlamaMemoryTests PRIVATE IILOCALLLM_TEST_DARWIN_PREFETCH=1)
            iillm_command(iiLocalLLM.llama_memory "${CMAKE_COMMAND}" -E env
                "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:iiLocalLLMLlamaMmapProbe>"
                "$<TARGET_FILE:iiLocalLLMLlamaMemoryTests>")
        else()
            iillm_test(iiLocalLLM.llama_memory iiLocalLLMLlamaMemoryTests)
        endif()
        add_executable(iiLocalLLMNativeGrammarTests tests/native_grammar_tests.cpp)
        target_link_libraries(iiLocalLLMNativeGrammarTests PRIVATE iiFileProvider::iiFileProvider llama-common iiLocalLLM::iiLocalLLM)
        target_include_directories(iiLocalLLMNativeGrammarTests PRIVATE "${_llama_common_source_dir}/../src")
        target_compile_definitions(iiLocalLLMNativeGrammarTests PRIVATE
            IILOCALLLM_LLAMA_TEMPLATES="${_llama_common_source_dir}/../models/templates")
        iillm_test(iiLocalLLM.native_grammar iiLocalLLMNativeGrammarTests)
        set_tests_properties(iiLocalLLM.native_grammar PROPERTIES TIMEOUT 60)
    endif()
    add_executable(iiLocalLLMHelloWorld tests/hello_world.cpp)
    target_link_libraries(iiLocalLLMHelloWorld PRIVATE iiLocalLLM::iiLocalLLM)
    set_target_properties(iiLocalLLMHelloWorld PROPERTIES CXX_EXTENSIONS OFF)
    iillm_test(iiLocalLLM.hello_world iiLocalLLMHelloWorld)
    if(NOT CMAKE_CROSSCOMPILING)
        iillm_command(iiLocalLLM.llama_memory_cli "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/llama_memory_cli_tests.py" "$<TARGET_FILE:iiLocalLLMD>")
    endif()
    if(IILOCALLLM_WITH_LLAMA)
        foreach(_kind VISION AUDIO)
            if(_kind STREQUAL "VISION")
                set(_mode vision)
                set(_media "${IILOCALLLM_TEST_IMAGE}")
            else()
                set(_mode audio)
                set(_media "${IILOCALLLM_TEST_AUDIO}")
            endif()
        endforeach()
    endif()
    add_executable(iiLocalLLMCTestSupportTests tests/ctest_support.cpp)
    iillm_test(iiLocalLLM.ctest_support iiLocalLLMCTestSupportTests)
    add_executable(iiLocalLLMParameterTests tests/parameter_tests.cpp)
    target_link_libraries(iiLocalLLMParameterTests PRIVATE iiLocalLLM::iiLocalLLM)
    iillm_test(iiLocalLLM.parameters iiLocalLLMParameterTests)
    add_executable(iiLocalLLMResidencyTests tests/residency_tests.cpp src/service/ModelResidencyManager.cpp src/service/Scheduler.cpp)
    target_link_libraries(iiLocalLLMResidencyTests PRIVATE iiLocalLLM::iiLocalLLM)
    iillm_test(iiLocalLLM.residency iiLocalLLMResidencyTests)
    add_executable(iiLocalLLMSchedulerIsolationTests tests/scheduler_isolation.cpp src/service/Scheduler.cpp)
    target_link_libraries(iiLocalLLMSchedulerIsolationTests PRIVATE iiLocalLLM::iiLocalLLM)
    iillm_test(iiLocalLLM.scheduler_isolation iiLocalLLMSchedulerIsolationTests)
    set_tests_properties(iiLocalLLM.scheduler_isolation PROPERTIES TIMEOUT 45)
    add_executable(iiLocalLLMEventWaitTests tests/event_wait_tests.cpp)
    target_link_libraries(iiLocalLLMEventWaitTests PRIVATE iiLocalLLM::iiLocalLLM)
    iillm_test(iiLocalLLM.event_wait iiLocalLLMEventWaitTests)
    add_executable(iiLocalLLMServiceTests tests/service_tests.cpp)
    target_link_libraries(iiLocalLLMServiceTests PRIVATE iiLocalLLM::iiLocalLLM)
    iillm_test(iiLocalLLM.service iiLocalLLMServiceTests)
    iillm_test(iiLocalLLM.service_offline iiLocalLLMServiceTests --offline)
    set_tests_properties(iiLocalLLM.service_offline PROPERTIES TIMEOUT 60)
    set_tests_properties(iiLocalLLM.service PROPERTIES TIMEOUT 60)
    add_executable(iiLocalLLMHardwareTests tests/hardware_tests.cpp src/service/Managers.cpp)
    target_link_libraries(iiLocalLLMHardwareTests PRIVATE iiLocalLLM::iiLocalLLM)
    iillm_test(iiLocalLLM.hardware_policy iiLocalLLMHardwareTests)
    iillm_test(iiLocalLLM.hardware_policy_offline iiLocalLLMHardwareTests --offline)
    set_tests_properties(iiLocalLLM.hardware_policy_offline PROPERTIES TIMEOUT 60)
    set_tests_properties(iiLocalLLM.hardware_policy PROPERTIES TIMEOUT 60)
    add_executable(iiLocalLLMCatalogTests tests/catalog_tests.cpp)
    target_link_libraries(iiLocalLLMCatalogTests PRIVATE iiLocalLLM::iiLocalLLM)
    iillm_test(iiLocalLLM.model_catalog iiLocalLLMCatalogTests)
    set_tests_properties(iiLocalLLM.model_catalog PROPERTIES TIMEOUT 60)
    add_executable(iiLocalLLMHttpTests tests/http_tests.cpp)
    target_link_libraries(iiLocalLLMHttpTests PRIVATE iiLocalLLM::iiLocalLLM iiNetwork::iiNetwork)
    if(WIN32)
        target_link_libraries(iiLocalLLMHttpTests PRIVATE ws2_32)
    endif()
    iillm_test(iiLocalLLM.http iiLocalLLMHttpTests)
    set_tests_properties(iiLocalLLM.http PROPERTIES TIMEOUT 90)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    file(TO_CMAKE_PATH "${Python3_EXECUTABLE}" Python3_EXECUTABLE)
    iillm_command(iiLocalLLM.parameters_ctest_contract "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ctest_parameters.py")
    iillm_command(iiLocalLLM.catalog_ctest_contract "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ctest_catalog.py")
    iillm_command(iiLocalLLM.native_grammar_ctest_contract "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ctest_native_grammar.py")
    iillm_command(iiLocalLLM.residency_ctest_contract "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ctest_residency.py")
    iillm_command(iiLocalLLM.hardware_ctest_contract "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ctest_hardware.py")
    iillm_command(iiLocalLLM.service_ctest_contract "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ctest_service.py")
    iillm_command(iiLocalLLM.http_ctest_contract "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ctest_http.py")
    set(_versioned_executables)
    foreach(_entrypoint IN LISTS _versioned_entrypoints)
        list(APPEND _versioned_executables $<TARGET_FILE:${_entrypoint}>)
    endforeach()
    iillm_command(iiLocalLLM.parameter_catalog ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/parameter_catalog_tests.py)
    if(UNIX)
        set(_cli_fixture)
        if(IILOCALLLM_WITH_LLAMA AND IILOCALLLM_TEST_GGUF)
            set(_cli_fixture "${IILOCALLLM_TEST_GGUF}")
        endif()
        iillm_command(iiLocalLLM.cli ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_smoke.py
            $<TARGET_FILE:iiLocalLLMD> $<TARGET_FILE:iillm> ${_cli_fixture})
        set_tests_properties(iiLocalLLM.cli PROPERTIES TIMEOUT 150)
        if(IILOCALLLM_WITH_LLAMA AND IILOCALLLM_TEST_CHAT_GGUF)
            add_executable(iiLocalLLMNativeSchemaSmoke tests/native_schema_smoke.cpp)
            target_link_libraries(iiLocalLLMNativeSchemaSmoke PRIVATE iiLocalLLM::iiLocalLLM)
            iillm_test(iiLocalLLM.native_schema iiLocalLLMNativeSchemaSmoke "${IILOCALLLM_TEST_CHAT_GGUF}")
            set_tests_properties(iiLocalLLM.native_schema PROPERTIES TIMEOUT 90)
            add_executable(iiLocalLLMReasoningRuntimeSmoke tests/reasoning_runtime_smoke.cpp)
            target_link_libraries(iiLocalLLMReasoningRuntimeSmoke PRIVATE iiLocalLLM::iiLocalLLM)
            iillm_test(iiLocalLLM.reasoning_template iiLocalLLMReasoningRuntimeSmoke "${IILOCALLLM_TEST_CHAT_GGUF}")
            set_tests_properties(iiLocalLLM.reasoning_template PROPERTIES TIMEOUT 90)
            iillm_command(iiLocalLLM.chat ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/chat_smoke.py
                $<TARGET_FILE:iiLocalLLMD> $<TARGET_FILE:iillm> "${IILOCALLLM_TEST_CHAT_GGUF}")
            set_tests_properties(iiLocalLLM.chat PROPERTIES TIMEOUT 300 LABELS "inference")
        endif()
    endif()
    iillm_command(iiLocalLLM.mlx_cache_policy ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/mlx_worker_tests.py)
    iillm_command(iiLocalLLM.mlx_import_index ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/mlx_import_index_tests.py)
    set(_iillm_inference_test_option)
    if(NOT _iillm_expect_inference)
        set(_iillm_inference_test_option EXCLUDE_FROM_ALL)
    endif()
    add_executable(iiLocalLLMRuntimeSmoke ${_iillm_inference_test_option} tests/runtime_smoke.cpp)
    target_link_libraries(iiLocalLLMRuntimeSmoke PRIVATE iiLocalLLM::iiLocalLLM)
    add_executable(iiLocalLLMCpuRuntimeSmoke ${_iillm_inference_test_option} tests/cpu_runtime_smoke.cpp)
    target_link_libraries(iiLocalLLMCpuRuntimeSmoke PRIVATE iiLocalLLM::iiLocalLLM)
    if(TARGET ggml-metal)
        add_executable(iiLocalLLMMetalTop9Smoke tests/metal_top9_smoke.cpp)
        target_link_libraries(iiLocalLLMMetalTop9Smoke PRIVATE ggml-metal ggml-base)
        iillm_test(iiLocalLLM.metal_top9 iiLocalLLMMetalTop9Smoke)
        set_tests_properties(iiLocalLLM.metal_top9 PROPERTIES TIMEOUT 120
            ENVIRONMENT "GGML_METAL_NO_RESIDENCY=1" SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    endif()
    if(IILOCALLLM_WITH_LLAMA AND IILOCALLLM_TEST_NEMOTRON_BOLT_GGUF)
        add_executable(iiLocalLLMNemotronBoltSmoke tests/nemotron_bolt_smoke.cpp)
        target_link_libraries(iiLocalLLMNemotronBoltSmoke PRIVATE iiLocalLLM::iiLocalLLM)
        iillm_test(iiLocalLLM.nemotron_bolt iiLocalLLMNemotronBoltSmoke
            "${IILOCALLLM_TEST_NEMOTRON_BOLT_GGUF}")
        set_tests_properties(iiLocalLLM.nemotron_bolt PROPERTIES TIMEOUT 1800 LABELS "inference")
    endif()
    if(IILOCALLLM_WITH_LLAMA AND IILOCALLLM_TEST_GGUF)
        iillm_test(iiLocalLLM.llama_inference iiLocalLLMRuntimeSmoke llama.cpp "${IILOCALLLM_TEST_GGUF}" chatml)
        set_tests_properties(iiLocalLLM.llama_inference PROPERTIES TIMEOUT 180 LABELS "inference")
        iillm_test(iiLocalLLM.llama_cpu_inference iiLocalLLMCpuRuntimeSmoke llama.cpp "${IILOCALLLM_TEST_GGUF}")
        set_tests_properties(iiLocalLLM.llama_cpu_inference PROPERTIES TIMEOUT 180 LABELS "inference")
        iillm_test(iiLocalLLM.llama_resident_inference iiLocalLLMCpuRuntimeSmoke
            llama.cpp "${IILOCALLLM_TEST_GGUF}" resident)
        set_tests_properties(iiLocalLLM.llama_resident_inference PROPERTIES TIMEOUT 180 LABELS "inference"
            ENVIRONMENT "GGML_METAL_NO_RESIDENCY=1")
        if(UNIX)
            iillm_command(iiLocalLLM.daemon ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/daemon_smoke.py
                $<TARGET_FILE:iiLocalLLMService> "${IILOCALLLM_TEST_GGUF}")
            set_tests_properties(iiLocalLLM.daemon PROPERTIES TIMEOUT 70 LABELS "inference")
        endif()
    endif()
    if(IILOCALLLM_TEST_MLX_MODEL)
        iillm_command(iiLocalLLM.mlx_sampling "${IILOCALLLM_MLX_PYTHON}" -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/mlx_sampler_tests.py)
        iillm_test(iiLocalLLM.mlx_inference iiLocalLLMRuntimeSmoke mlx "${IILOCALLLM_TEST_MLX_MODEL}"
            "${IILOCALLLM_MLX_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/src/runtimes/mlx_worker.py")
        set_tests_properties(iiLocalLLM.mlx_inference PROPERTIES TIMEOUT 180 LABELS "inference")
        iillm_test(iiLocalLLM.mlx_cpu_inference iiLocalLLMCpuRuntimeSmoke mlx "${IILOCALLLM_TEST_MLX_MODEL}"
            "${IILOCALLLM_MLX_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/src/runtimes/mlx_worker.py")
        set_tests_properties(iiLocalLLM.mlx_cpu_inference PROPERTIES TIMEOUT 180 LABELS "inference")
    endif()
    get_property(_iilocal_tests DIRECTORY PROPERTY TESTS)
    if(APPLE)
        set_property(TEST ${_iilocal_tests} APPEND PROPERTY ENVIRONMENT_MODIFICATION
            "DYLD_LIBRARY_PATH=unset:" "DYLD_FRAMEWORK_PATH=unset:"
            "DYLD_FALLBACK_LIBRARY_PATH=unset:" "DYLD_VERSIONED_LIBRARY_PATH=unset:"
            "DYLD_VERSIONED_FRAMEWORK_PATH=unset:")
    endif()
endif()
install(TARGETS iiLocalLLM EXPORT iiLocalLLMTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(TARGETS iiLocalLLMService iiLocalLLMD iillm RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES src/core/iiLocalLLM.h src/core/Types.h src/core/Parameters.h src/hardware/Hardware.h src/hardware/Memory.h src/models/ModelManifest.h src/models/ModelCatalog.h src/models/ModelInfo.h src/models/ModelPull.h src/runtimes/Runtime.h src/service/Service.h src/service/LocalIpcServer.h src/service/HttpApiServer.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES src/service/Rpc.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/iiLocalLLM)
if(NOT WIN32)
    # Retain the legacy flat spelling where it cannot shadow Windows rpc.h.
    install(FILES src/service/Rpc.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()
install(FILES src/media/Multimodal.h src/media/MediaContent.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES src/service/IpcClient.h src/service/IpcEndpoint.h src/service/PrivateFile.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES src/core/Export.h src/core/RequestId.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES catalog/parameters.json catalog/parameter-sources.json catalog/parameter-coverage.json DESTINATION ${CMAKE_INSTALL_DATADIR}/iiLocalLLM)
install(FILES catalog/registry.json DESTINATION ${CMAKE_INSTALL_DATADIR}/iiLocalLLM)
install(FILES README.md LICENSE THIRD_PARTY_NOTICES.md DESTINATION ${CMAKE_INSTALL_DATADIR}/iiLocalLLM)
install(DIRECTORY docs/ DESTINATION ${CMAKE_INSTALL_DATADIR}/iiLocalLLM/docs)
install(FILES src/runtimes/mlx_worker.py src/runtimes/mlx_sample_utils.py src/runtimes/mlx_import_index.py src/runtimes/mlx-requirements.txt src/runtimes/llama_memory.py DESTINATION ${CMAKE_INSTALL_DATADIR}/iiLocalLLM/runtimes)
install(FILES third_party/cpp-httplib/LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/iiLocalLLM/licenses RENAME cpp-httplib.LICENSE)
if(IILOCALLLM_WITH_LLAMA)
    get_target_property(_llama_source_dir llama SOURCE_DIR)
    install(FILES "${_llama_source_dir}/../LICENSE" DESTINATION ${CMAKE_INSTALL_DATADIR}/iiLocalLLM/licenses RENAME llama.cpp.LICENSE)
    install(DIRECTORY third_party/llama-common/ DESTINATION ${CMAKE_INSTALL_DATADIR}/iiLocalLLM/licenses/llama-common)
    install(DIRECTORY "${_llama_source_dir}/../vendor/miniaudio" "${_llama_source_dir}/../vendor/stb" "${_llama_source_dir}/../vendor/hash"
        DESTINATION ${CMAKE_INSTALL_DATADIR}/iiLocalLLM/licenses/llama-mtmd PATTERN "CMakeLists.txt" EXCLUDE)
endif()
export(EXPORT iiLocalLLMTargets NAMESPACE iiLocalLLM::)
install(EXPORT iiLocalLLMTargets
    FILE iiLocalLLMTargets.cmake
    NAMESPACE iiLocalLLM::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/iiLocalLLM
)

configure_package_config_file(cmake/iiLocalLLMConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/iiLocalLLMConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/iiLocalLLM
)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/iiLocalLLMConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMinorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/iiLocalLLMConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/iiLocalLLMConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/iiLocalLLM
)
