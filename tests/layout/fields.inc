/* tests/layout/fields.inc: every type and field of logos_types.h (core ce16e2e), for the layout check.
 * Included by probe_c.c (the C compiler) and probe_cpp.cpp (the C++ compiler, through the SDK's
 * abi.hpp); the two outputs must be equal, and equal on every leg. On clang legs `complete.sh`
 * checks this list against the C compiler's own record dump, so a field the list misses fails.
 *
 *   LAYOUT_SCALAR(type)           size and alignment
 *   LAYOUT_RECORD(type, tag)      size and alignment; `tag` is the name clang's dump gives it
 *   LAYOUT_FIELD(type, member)    offset and size, under the last LAYOUT_RECORD
 */
LAYOUT_SCALAR(logos_error_code_t)
LAYOUT_SCALAR(logos_bstr_size_1_4096_t)
LAYOUT_SCALAR(logos_invalid_params_reason_kind_t)
LAYOUT_SCALAR(logos_invalid_params_path_segment_kind_t)
LAYOUT_SCALAR(logos_subscription_id_t)
LAYOUT_SCALAR(logos_async_complete_fn)
LAYOUT_SCALAR(logos_publish_fn)
LAYOUT_SCALAR(logos_event_handler_t)
LAYOUT_SCALAR(logos_route_end_handler_t)
LAYOUT_SCALAR(logos_subscription_end_handler_t)
LAYOUT_SCALAR(bool)

LAYOUT_RECORD(logos_bstr_size_0_t, logos_bstr_size_0)
LAYOUT_FIELD(logos_bstr_size_0_t, _empty)

LAYOUT_RECORD(logos_tuple_size_0_t, logos_tuple_size_0)
LAYOUT_FIELD(logos_tuple_size_0_t, _empty)

LAYOUT_RECORD(logos_error_detail_t, logos_bstr_error_detail)
LAYOUT_FIELD(logos_error_detail_t, data)
LAYOUT_FIELD(logos_error_detail_t, len)

LAYOUT_RECORD(logos_invalid_params_reason_t, logos_choice_invalid_params_reason)
LAYOUT_FIELD(logos_invalid_params_reason_t, kind)

LAYOUT_RECORD(logos_invalid_params_path_segment_t, logos_choice_invalid_params_path_segment)
LAYOUT_FIELD(logos_invalid_params_path_segment_t, kind)
LAYOUT_FIELD(logos_invalid_params_path_segment_t, value)
LAYOUT_FIELD(logos_invalid_params_path_segment_t, value.arm_0)
LAYOUT_FIELD(logos_invalid_params_path_segment_t, value.arm_1)

LAYOUT_RECORD(logos_invalid_params_detail_t, logos_map_invalid_params_detail)
LAYOUT_FIELD(logos_invalid_params_detail_t, has_path)
LAYOUT_FIELD(logos_invalid_params_detail_t, path)
LAYOUT_FIELD(logos_invalid_params_detail_t, path_count)
LAYOUT_FIELD(logos_invalid_params_detail_t, reason)

LAYOUT_RECORD(logos_schema_commitment_t, logos_map_schema_commitment)
LAYOUT_FIELD(logos_schema_commitment_t, commitment_model)
LAYOUT_FIELD(logos_schema_commitment_t, hash_profile)
LAYOUT_FIELD(logos_schema_commitment_t, hash_suite)
LAYOUT_FIELD(logos_schema_commitment_t, schema_root)

LAYOUT_RECORD(logos_value_commitment_t, logos_map_value_commitment)
LAYOUT_FIELD(logos_value_commitment_t, schema_subtree_root)
LAYOUT_FIELD(logos_value_commitment_t, value_root)

LAYOUT_RECORD(logos_result_t, logos_result_t)
LAYOUT_FIELD(logos_result_t, code)
LAYOUT_FIELD(logos_result_t, message)
LAYOUT_FIELD(logos_result_t, detail)
LAYOUT_FIELD(logos_result_t, detail_len)

LAYOUT_RECORD(logos_response_owner_t, logos_response_owner)
LAYOUT_FIELD(logos_response_owner_t, state)
LAYOUT_FIELD(logos_response_owner_t, release)

LAYOUT_RECORD(logos_utf8_view_t, logos_utf8_view_t)
LAYOUT_FIELD(logos_utf8_view_t, data)
LAYOUT_FIELD(logos_utf8_view_t, len)

LAYOUT_RECORD(logos_caller_view_t, logos_caller_view_t)
LAYOUT_FIELD(logos_caller_view_t, kind)
LAYOUT_FIELD(logos_caller_view_t, value)
LAYOUT_FIELD(logos_caller_view_t, value.module)
LAYOUT_FIELD(logos_caller_view_t, value.module.runtime_instance_id)
LAYOUT_FIELD(logos_caller_view_t, value.module.module_instance_id)
LAYOUT_FIELD(logos_caller_view_t, value.system_service)
LAYOUT_FIELD(logos_caller_view_t, value.admission)
LAYOUT_FIELD(logos_caller_view_t, value.admission.target_runtime)
LAYOUT_FIELD(logos_caller_view_t, value.admission.admission_id)

LAYOUT_RECORD(logos_invocation_context_t, logos_invocation_context)
LAYOUT_FIELD(logos_invocation_context_t, vtable)
LAYOUT_FIELD(logos_invocation_context_t, state)

LAYOUT_RECORD(logos_invocation_context_vtable_t, logos_invocation_context_vtable)
LAYOUT_FIELD(logos_invocation_context_vtable_t, abi_version)
LAYOUT_FIELD(logos_invocation_context_vtable_t, struct_size)
LAYOUT_FIELD(logos_invocation_context_vtable_t, caller)
LAYOUT_FIELD(logos_invocation_context_vtable_t, is_cancelled)
LAYOUT_FIELD(logos_invocation_context_vtable_t, publish)

LAYOUT_RECORD(logos_invocation_access_t, logos_invocation_access_t)
LAYOUT_FIELD(logos_invocation_access_t, state)
LAYOUT_FIELD(logos_invocation_access_t, current)

LAYOUT_RECORD(logos_async_options_t, logos_async_options_t)
LAYOUT_FIELD(logos_async_options_t, abi_version)
LAYOUT_FIELD(logos_async_options_t, struct_size)
LAYOUT_FIELD(logos_async_options_t, has_timeout)
LAYOUT_FIELD(logos_async_options_t, timeout_ms)

LAYOUT_RECORD(logos_async_callbacks_t, logos_async_callbacks_t)
LAYOUT_FIELD(logos_async_callbacks_t, abi_version)
LAYOUT_FIELD(logos_async_callbacks_t, struct_size)
LAYOUT_FIELD(logos_async_callbacks_t, complete)
LAYOUT_FIELD(logos_async_callbacks_t, user_data)

LAYOUT_RECORD(logos_async_call_t, logos_async_call)
LAYOUT_FIELD(logos_async_call_t, vtable)
LAYOUT_FIELD(logos_async_call_t, state)

LAYOUT_RECORD(logos_async_call_vtable_t, logos_async_call_vtable)
LAYOUT_FIELD(logos_async_call_vtable_t, abi_version)
LAYOUT_FIELD(logos_async_call_vtable_t, struct_size)
LAYOUT_FIELD(logos_async_call_vtable_t, submit)
LAYOUT_FIELD(logos_async_call_vtable_t, cancel)
LAYOUT_FIELD(logos_async_call_vtable_t, release)

LAYOUT_RECORD(logos_provider_invocation_t, logos_provider_invocation)
LAYOUT_FIELD(logos_provider_invocation_t, abi_version)
LAYOUT_FIELD(logos_provider_invocation_t, struct_size)
LAYOUT_FIELD(logos_provider_invocation_t, method)
LAYOUT_FIELD(logos_provider_invocation_t, params_cbor)
LAYOUT_FIELD(logos_provider_invocation_t, params_cbor_len)
LAYOUT_FIELD(logos_provider_invocation_t, context)
LAYOUT_FIELD(logos_provider_invocation_t, complete)
LAYOUT_FIELD(logos_provider_invocation_t, execution_release)

LAYOUT_RECORD(logos_async_provider_api_t, logos_async_provider_api_t)
LAYOUT_FIELD(logos_async_provider_api_t, abi_version)
LAYOUT_FIELD(logos_async_provider_api_t, struct_size)
LAYOUT_FIELD(logos_async_provider_api_t, submit)
LAYOUT_FIELD(logos_async_provider_api_t, request_cancel)

LAYOUT_RECORD(logos_module_init_input_t, logos_module_init_input_t)
LAYOUT_FIELD(logos_module_init_input_t, abi_version)
LAYOUT_FIELD(logos_module_init_input_t, struct_size)
LAYOUT_FIELD(logos_module_init_input_t, runtime_control)
LAYOUT_FIELD(logos_module_init_input_t, publish_user_data)
LAYOUT_FIELD(logos_module_init_input_t, publish)
LAYOUT_FIELD(logos_module_init_input_t, state_dir)
LAYOUT_FIELD(logos_module_init_input_t, configuration_cbor)
LAYOUT_FIELD(logos_module_init_input_t, configuration_cbor_len)
LAYOUT_FIELD(logos_module_init_input_t, invocation_access)

LAYOUT_RECORD(logos_runtime_control_binding_t, logos_runtime_control_binding)
LAYOUT_FIELD(logos_runtime_control_binding_t, vtable)
LAYOUT_FIELD(logos_runtime_control_binding_t, state)

LAYOUT_RECORD(logos_route_handle_t, logos_route_handle)
LAYOUT_FIELD(logos_route_handle_t, vtable)
LAYOUT_FIELD(logos_route_handle_t, state)

LAYOUT_RECORD(logos_runtime_control_vtable_t, logos_runtime_control_vtable)
LAYOUT_FIELD(logos_runtime_control_vtable_t, abi_version)
LAYOUT_FIELD(logos_runtime_control_vtable_t, struct_size)
LAYOUT_FIELD(logos_runtime_control_vtable_t, schema_root)
LAYOUT_FIELD(logos_runtime_control_vtable_t, call)
LAYOUT_FIELD(logos_runtime_control_vtable_t, release_response)
LAYOUT_FIELD(logos_runtime_control_vtable_t, subscribe)
LAYOUT_FIELD(logos_runtime_control_vtable_t, unsubscribe)
LAYOUT_FIELD(logos_runtime_control_vtable_t, materialize_route)
LAYOUT_FIELD(logos_runtime_control_vtable_t, connect_remote)
LAYOUT_FIELD(logos_runtime_control_vtable_t, release)
LAYOUT_FIELD(logos_runtime_control_vtable_t, prepare_call)
LAYOUT_FIELD(logos_runtime_control_vtable_t, observe_subscription_end)

LAYOUT_RECORD(logos_route_vtable_t, logos_route_vtable)
LAYOUT_FIELD(logos_route_vtable_t, abi_version)
LAYOUT_FIELD(logos_route_vtable_t, struct_size)
LAYOUT_FIELD(logos_route_vtable_t, call)
LAYOUT_FIELD(logos_route_vtable_t, release_response)
LAYOUT_FIELD(logos_route_vtable_t, subscribe)
LAYOUT_FIELD(logos_route_vtable_t, unsubscribe)
LAYOUT_FIELD(logos_route_vtable_t, release)
LAYOUT_FIELD(logos_route_vtable_t, prepare_call)
LAYOUT_FIELD(logos_route_vtable_t, observe_end)
LAYOUT_FIELD(logos_route_vtable_t, observe_subscription_end)
