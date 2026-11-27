# For the explicitly marked host-backed GGUF reader, follow the file loader's
# treatment of optional and fused tensors. The pinned upstream virtual loader
# otherwise invents missing optional tensors and ignores present fused tensors.
# The original resource checkout remains untouched; unknown revisions fail.
function(iilocal_fix_embedded_gguf_tensors)
    get_target_property(_root llama SOURCE_DIR)
    set(_original "${_root}/llama-model-loader.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_original}")
    file(READ "${_original}" _source)
    set(_before [=[    if (files.empty()) {
        if (flags & TENSOR_SKIP_IF_VIRTUAL) {
            return nullptr;
        }
        ggml_type type = GGML_TYPE_F32;
        const int64_t tid = gguf_find_tensor(metadata, tn.str().c_str());
        if (tid != -1) {]=])
    set(_after [=[    if (files.empty()) {
        const int64_t iilocal_marker = gguf_find_key(metadata, "iilocal.gguf_range_source");
        const bool iilocal_range = iilocal_marker >= 0 && gguf_get_kv_type(metadata, iilocal_marker) == GGUF_TYPE_BOOL && gguf_get_val_bool(metadata, iilocal_marker);
        if ((flags & TENSOR_SKIP_IF_VIRTUAL) && !iilocal_range) {
            return nullptr;
        }
        ggml_type type = GGML_TYPE_F32;
        const int64_t tid = gguf_find_tensor(metadata, tn.str().c_str());
        if (iilocal_range && tid < 0) {
            if (flags & TENSOR_NOT_REQUIRED) return nullptr;
            throw std::runtime_error(format("required embedded tensor '%s' is missing", tn.str().c_str()));
        }
        if (tid != -1) {]=])
    string(FIND "${_source}" "${_before}" _position)
    if(_position EQUAL -1)
        message(FATAL_ERROR "Unknown llama virtual tensor loader: review embedded GGUF compatibility")
    endif()
    string(REPLACE "${_before}" "" _remaining "${_source}")
    string(LENGTH "${_source}" _source_length)
    string(LENGTH "${_remaining}" _remaining_length)
    string(LENGTH "${_before}" _anchor_length)
    math(EXPR _removed "${_source_length} - ${_remaining_length}")
    if(NOT _removed EQUAL _anchor_length)
        message(FATAL_ERROR "Cannot identify a unique llama virtual tensor loader")
    endif()
    string(REPLACE "${_before}" "${_after}" _patched "${_source}")
    set(_before_reuse [=[        ggml_backend_buffer_type_t buft = buft_for_tensor(&t_meta);
        GGML_ASSERT(buft != nullptr);
        ggml_context * ctx = ctx_for_buft(buft);
        ggml_tensor * ret = ggml_dup_tensor(ctx, &t_meta);]=])
    set(_after_reuse [=[        ggml_backend_buffer_type_t buft = buft_for_tensor(&t_meta);
        GGML_ASSERT(buft != nullptr);
        ggml_context * ctx = ctx_for_buft(buft);
        if (iilocal_range) {
            ggml_tensor * existing = ggml_get_tensor(ctx, tn.str().c_str());
            if (existing) {
                if (existing->type != t_meta.type || !std::equal(existing->ne, existing->ne + GGML_MAX_DIMS, t_meta.ne))
                    throw std::runtime_error(format("embedded tensor '%s' has conflicting shapes", tn.str().c_str()));
                return existing;
            }
        }
        ggml_tensor * ret = ggml_dup_tensor(ctx, &t_meta);]=])
    string(FIND "${_patched}" "${_before_reuse}" _reuse_position)
    if(_reuse_position EQUAL -1)
        message(FATAL_ERROR "Unknown llama virtual tensor allocation: review tied-weight reuse")
    endif()
    string(REPLACE "${_before_reuse}" "" _without_reuse "${_patched}")
    string(LENGTH "${_patched}" _patched_length)
    string(LENGTH "${_without_reuse}" _without_reuse_length)
    string(LENGTH "${_before_reuse}" _reuse_length)
    math(EXPR _reuse_removed "${_patched_length} - ${_without_reuse_length}")
    if(NOT _reuse_removed EQUAL _reuse_length)
        message(FATAL_ERROR "Cannot identify a unique llama virtual tensor allocation")
    endif()
    string(REPLACE "${_before_reuse}" "${_after_reuse}" _patched "${_patched}")
    set(_copy "${CMAKE_CURRENT_BINARY_DIR}/llama-patches/embedded-llama-model-loader.cpp")
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/llama-patches")
    set(_existing "")
    if(EXISTS "${_copy}")
        file(READ "${_copy}" _existing)
    endif()
    if(NOT _existing STREQUAL _patched)
        file(WRITE "${_copy}" "${_patched}")
    endif()
    get_target_property(_sources llama SOURCES)
    set(_updated "")
    set(_count 0)
    foreach(_item IN LISTS _sources)
        get_filename_component(_absolute "${_item}" ABSOLUTE BASE_DIR "${_root}")
        if(_absolute STREQUAL _original)
            list(APPEND _updated "${_copy}")
            math(EXPR _count "${_count}+1")
        else()
            list(APPEND _updated "${_item}")
        endif()
    endforeach()
    if(NOT _count EQUAL 1)
        message(FATAL_ERROR "Cannot identify the llama model loader source uniquely")
    endif()
    set_source_files_properties("${_copy}" TARGET_DIRECTORY llama PROPERTIES INCLUDE_DIRECTORIES "${_root}")
    set_property(TARGET llama PROPERTY SOURCES "${_updated}")
endfunction()
