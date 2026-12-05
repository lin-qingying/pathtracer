# UI Device 运行时能力证据

日期：2026-12-05T14:51:40.078066300+08:00  
runId：`ui-device-1796453480922`  
MC 26.3 / Java 25.0.2+10-69。

本报告由 `present/UiDeviceCapabilityProbe` 生成；当前只验证 UI device 的创建期能力与原版呈现排队边界。尚未验证 Native 同 GPU 匹配、共享分配导入、ready/released 双设备同步、全场景阻断、跨设备资源重建/关闭。本次会话是显式专项探查，不能作为正式新模式验收。

Vulkan 1.2 已包含 external memory/semaphore、external capability、get_physical_device_properties2、get_memory_requirements2 与 dedicated allocation；两个 Win32 扩展仍需显式启用，无附加 binary semaphore feature。timeline 跨设备方案不属于本次能力结论。

## 真实设备创建参数

来源：`VulkanBackend.createDevice(FeatureSet,VulkanPhysicalDevice)` 的 `VK12.vkCreateDevice` 调用边界。

物理设备句柄：0x245f4fe5940。

| 属性 | 实测值 |
|---|---|
|GPU|NVIDIA GeForce RTX 3050 Laptop GPU|
|API|1.4.325|
|vendorID/deviceID|0x10de/0x25a2|
|deviceUUID|415bfb5035d68498c4808c9abeab403f|
|driverUUID|20fa75333a7757ad83daa896e5e9542d|
|deviceLUIDValid|true|
|deviceLUID（原始字节序）|9ee4000000000000|
|deviceNodeMask|1|
|driverVersion（原始 uint32）|2483027968|
|driverID|4|
|driverName|NVIDIA|
|driverInfo|592.00|

### 物理设备支持的扩展

- `VK_AMD_buffer_marker`
- `VK_EXT_4444_formats`
- `VK_EXT_attachment_feedback_loop_dynamic_state`
- `VK_EXT_attachment_feedback_loop_layout`
- `VK_EXT_blend_operation_advanced`
- `VK_EXT_border_color_swizzle`
- `VK_EXT_buffer_device_address`
- `VK_EXT_calibrated_timestamps`
- `VK_EXT_color_write_enable`
- `VK_EXT_conditional_rendering`
- `VK_EXT_conservative_rasterization`
- `VK_EXT_custom_border_color`
- `VK_EXT_depth_bias_control`
- `VK_EXT_depth_clamp_control`
- `VK_EXT_depth_clamp_zero_one`
- `VK_EXT_depth_clip_control`
- `VK_EXT_depth_clip_enable`
- `VK_EXT_depth_range_unrestricted`
- `VK_EXT_descriptor_buffer`
- `VK_EXT_descriptor_indexing`
- `VK_EXT_device_address_binding_report`
- `VK_EXT_device_fault`
- `VK_EXT_device_generated_commands`
- `VK_EXT_discard_rectangles`
- `VK_EXT_dynamic_rendering_unused_attachments`
- `VK_EXT_extended_dynamic_state`
- `VK_EXT_extended_dynamic_state2`
- `VK_EXT_extended_dynamic_state3`
- `VK_EXT_external_memory_host`
- `VK_EXT_fragment_shader_interlock`
- `VK_EXT_full_screen_exclusive`
- `VK_EXT_global_priority`
- `VK_EXT_global_priority_query`
- `VK_EXT_graphics_pipeline_library`
- `VK_EXT_hdr_metadata`
- `VK_EXT_host_image_copy`
- `VK_EXT_host_query_reset`
- `VK_EXT_image_2d_view_of_3d`
- `VK_EXT_image_robustness`
- `VK_EXT_image_sliced_view_of_3d`
- `VK_EXT_image_view_min_lod`
- `VK_EXT_index_type_uint8`
- `VK_EXT_inline_uniform_block`
- `VK_EXT_legacy_vertex_attributes`
- `VK_EXT_line_rasterization`
- `VK_EXT_load_store_op_none`
- `VK_EXT_memory_budget`
- `VK_EXT_memory_priority`
- `VK_EXT_mesh_shader`
- `VK_EXT_multi_draw`
- `VK_EXT_mutable_descriptor_type`
- `VK_EXT_nested_command_buffer`
- `VK_EXT_non_seamless_cube_map`
- `VK_EXT_opacity_micromap`
- `VK_EXT_pageable_device_local_memory`
- `VK_EXT_pci_bus_info`
- `VK_EXT_pipeline_creation_cache_control`
- `VK_EXT_pipeline_creation_feedback`
- `VK_EXT_pipeline_library_group_handles`
- `VK_EXT_pipeline_robustness`
- `VK_EXT_post_depth_coverage`
- `VK_EXT_present_mode_fifo_latest_ready`
- `VK_EXT_primitive_topology_list_restart`
- `VK_EXT_primitives_generated_query`
- `VK_EXT_private_data`
- `VK_EXT_provoking_vertex`
- `VK_EXT_queue_family_foreign`
- `VK_EXT_robustness2`
- `VK_EXT_sample_locations`
- `VK_EXT_sampler_filter_minmax`
- `VK_EXT_scalar_block_layout`
- `VK_EXT_separate_stencil_usage`
- `VK_EXT_shader_atomic_float`
- `VK_EXT_shader_demote_to_helper_invocation`
- `VK_EXT_shader_image_atomic_int64`
- `VK_EXT_shader_module_identifier`
- `VK_EXT_shader_object`
- `VK_EXT_shader_replicated_composites`
- `VK_EXT_shader_subgroup_ballot`
- `VK_EXT_shader_subgroup_vote`
- `VK_EXT_shader_viewport_index_layer`
- `VK_EXT_subgroup_size_control`
- `VK_EXT_swapchain_maintenance1`
- `VK_EXT_texel_buffer_alignment`
- `VK_EXT_tooling_info`
- `VK_EXT_transform_feedback`
- `VK_EXT_vertex_attribute_divisor`
- `VK_EXT_vertex_attribute_robustness`
- `VK_EXT_vertex_input_dynamic_state`
- `VK_EXT_ycbcr_2plane_444_formats`
- `VK_EXT_ycbcr_image_arrays`
- `VK_EXT_zero_initialize_device_memory`
- `VK_GOOGLE_hlsl_functionality1`
- `VK_GOOGLE_user_type`
- `VK_KHR_16bit_storage`
- `VK_KHR_8bit_storage`
- `VK_KHR_acceleration_structure`
- `VK_KHR_bind_memory2`
- `VK_KHR_buffer_device_address`
- `VK_KHR_calibrated_timestamps`
- `VK_KHR_compute_shader_derivatives`
- `VK_KHR_cooperative_matrix`
- `VK_KHR_copy_commands2`
- `VK_KHR_create_renderpass2`
- `VK_KHR_dedicated_allocation`
- `VK_KHR_deferred_host_operations`
- `VK_KHR_depth_clamp_zero_one`
- `VK_KHR_depth_stencil_resolve`
- `VK_KHR_descriptor_update_template`
- `VK_KHR_device_group`
- `VK_KHR_draw_indirect_count`
- `VK_KHR_driver_properties`
- `VK_KHR_dynamic_rendering`
- `VK_KHR_dynamic_rendering_local_read`
- `VK_KHR_external_fence`
- `VK_KHR_external_fence_win32`
- `VK_KHR_external_memory`
- `VK_KHR_external_memory_win32`
- `VK_KHR_external_semaphore`
- `VK_KHR_external_semaphore_win32`
- `VK_KHR_format_feature_flags2`
- `VK_KHR_fragment_shader_barycentric`
- `VK_KHR_fragment_shading_rate`
- `VK_KHR_get_memory_requirements2`
- `VK_KHR_global_priority`
- `VK_KHR_image_format_list`
- `VK_KHR_imageless_framebuffer`
- `VK_KHR_index_type_uint8`
- `VK_KHR_line_rasterization`
- `VK_KHR_load_store_op_none`
- `VK_KHR_maintenance1`
- `VK_KHR_maintenance2`
- `VK_KHR_maintenance3`
- `VK_KHR_maintenance4`
- `VK_KHR_maintenance5`
- `VK_KHR_maintenance6`
- `VK_KHR_maintenance7`
- `VK_KHR_maintenance8`
- `VK_KHR_maintenance9`
- `VK_KHR_map_memory2`
- `VK_KHR_multiview`
- `VK_KHR_pipeline_binary`
- `VK_KHR_pipeline_executable_properties`
- `VK_KHR_pipeline_library`
- `VK_KHR_present_id`
- `VK_KHR_present_id2`
- `VK_KHR_present_mode_fifo_latest_ready`
- `VK_KHR_present_wait`
- `VK_KHR_present_wait2`
- `VK_KHR_push_descriptor`
- `VK_KHR_ray_query`
- `VK_KHR_ray_tracing_maintenance1`
- `VK_KHR_ray_tracing_pipeline`
- `VK_KHR_ray_tracing_position_fetch`
- `VK_KHR_relaxed_block_layout`
- `VK_KHR_robustness2`
- `VK_KHR_sampler_mirror_clamp_to_edge`
- `VK_KHR_sampler_ycbcr_conversion`
- `VK_KHR_separate_depth_stencil_layouts`
- `VK_KHR_shader_atomic_int64`
- `VK_KHR_shader_bfloat16`
- `VK_KHR_shader_clock`
- `VK_KHR_shader_draw_parameters`
- `VK_KHR_shader_expect_assume`
- `VK_KHR_shader_float16_int8`
- `VK_KHR_shader_float_controls`
- `VK_KHR_shader_float_controls2`
- `VK_KHR_shader_integer_dot_product`
- `VK_KHR_shader_maximal_reconvergence`
- `VK_KHR_shader_non_semantic_info`
- `VK_KHR_shader_quad_control`
- `VK_KHR_shader_relaxed_extended_instruction`
- `VK_KHR_shader_subgroup_extended_types`
- `VK_KHR_shader_subgroup_rotate`
- `VK_KHR_shader_subgroup_uniform_control_flow`
- `VK_KHR_shader_terminate_invocation`
- `VK_KHR_shader_untyped_pointers`
- `VK_KHR_spirv_1_4`
- `VK_KHR_storage_buffer_storage_class`
- `VK_KHR_swapchain`
- `VK_KHR_swapchain_maintenance1`
- `VK_KHR_swapchain_mutable_format`
- `VK_KHR_synchronization2`
- `VK_KHR_timeline_semaphore`
- `VK_KHR_unified_image_layouts`
- `VK_KHR_uniform_buffer_standard_layout`
- `VK_KHR_variable_pointers`
- `VK_KHR_vertex_attribute_divisor`
- `VK_KHR_video_decode_av1`
- `VK_KHR_video_decode_h264`
- `VK_KHR_video_decode_h265`
- `VK_KHR_video_decode_queue`
- `VK_KHR_video_decode_vp9`
- `VK_KHR_video_encode_h264`
- `VK_KHR_video_encode_h265`
- `VK_KHR_video_encode_intra_refresh`
- `VK_KHR_video_encode_quantization_map`
- `VK_KHR_video_encode_queue`
- `VK_KHR_video_maintenance1`
- `VK_KHR_video_maintenance2`
- `VK_KHR_video_queue`
- `VK_KHR_vulkan_memory_model`
- `VK_KHR_win32_keyed_mutex`
- `VK_KHR_workgroup_memory_explicit_layout`
- `VK_KHR_zero_initialize_workgroup_memory`
- `VK_NVX_binary_import`
- `VK_NVX_image_view_handle`
- `VK_NVX_multiview_per_view_attributes`
- `VK_NV_acquire_winrt_display`
- `VK_NV_clip_space_w_scaling`
- `VK_NV_cluster_acceleration_structure`
- `VK_NV_compute_shader_derivatives`
- `VK_NV_cooperative_matrix`
- `VK_NV_cooperative_matrix2`
- `VK_NV_cooperative_vector`
- `VK_NV_copy_memory_indirect`
- `VK_NV_corner_sampled_image`
- `VK_NV_coverage_reduction_mode`
- `VK_NV_cuda_kernel_launch`
- `VK_NV_dedicated_allocation`
- `VK_NV_dedicated_allocation_image_aliasing`
- `VK_NV_descriptor_pool_overallocation`
- `VK_NV_device_diagnostic_checkpoints`
- `VK_NV_device_diagnostics_config`
- `VK_NV_device_generated_commands`
- `VK_NV_device_generated_commands_compute`
- `VK_NV_disk_cache_utils`
- `VK_NV_external_compute_queue`
- `VK_NV_external_memory`
- `VK_NV_external_memory_win32`
- `VK_NV_fill_rectangle`
- `VK_NV_fragment_coverage_to_color`
- `VK_NV_fragment_shader_barycentric`
- `VK_NV_fragment_shading_rate_enums`
- `VK_NV_framebuffer_mixed_samples`
- `VK_NV_geometry_shader_passthrough`
- `VK_NV_inherited_viewport_scissor`
- `VK_NV_internal_nvpresent`
- `VK_NV_linear_color_attachment`
- `VK_NV_low_latency`
- `VK_NV_low_latency2`
- `VK_NV_memory_decompression`
- `VK_NV_mesh_shader`
- `VK_NV_optical_flow`
- `VK_NV_partitioned_acceleration_structure`
- `VK_NV_present_metering`
- `VK_NV_raw_access_chains`
- `VK_NV_ray_tracing`
- `VK_NV_ray_tracing_invocation_reorder`
- `VK_NV_ray_tracing_motion_blur`
- `VK_NV_representative_fragment_test`
- `VK_NV_sample_mask_override_coverage`
- `VK_NV_scissor_exclusive`
- `VK_NV_shader_atomic_float16_vector`
- `VK_NV_shader_image_footprint`
- `VK_NV_shader_sm_builtins`
- `VK_NV_shader_subgroup_partitioned`
- `VK_NV_shading_rate_image`
- `VK_NV_viewport_array2`
- `VK_NV_viewport_swizzle`
- `VK_NV_win32_keyed_mutex`

### ppEnabledExtensionNames（成功创建后才属于实际 enabled）

- `VK_AMD_buffer_marker`
- `VK_EXT_calibrated_timestamps`
- `VK_EXT_multi_draw`
- `VK_EXT_vertex_attribute_divisor`
- `VK_KHR_dynamic_rendering`
- `VK_KHR_external_memory_win32`
- `VK_KHR_external_semaphore_win32`
- `VK_KHR_push_descriptor`
- `VK_KHR_swapchain`
- `VK_KHR_synchronization2`

### pEnabledFeatures 与 pNext 的全部 VkBool32

| 结构字段 | 创建参数值 |
|---|---|
|VkPhysicalDeviceFeatures.alphaToOne|false|
|VkPhysicalDeviceFeatures.depthBiasClamp|false|
|VkPhysicalDeviceFeatures.depthBounds|false|
|VkPhysicalDeviceFeatures.depthClamp|false|
|VkPhysicalDeviceFeatures.drawIndirectFirstInstance|true|
|VkPhysicalDeviceFeatures.dualSrcBlend|false|
|VkPhysicalDeviceFeatures.fillModeNonSolid|true|
|VkPhysicalDeviceFeatures.fragmentStoresAndAtomics|false|
|VkPhysicalDeviceFeatures.fullDrawIndexUint32|false|
|VkPhysicalDeviceFeatures.geometryShader|false|
|VkPhysicalDeviceFeatures.imageCubeArray|false|
|VkPhysicalDeviceFeatures.independentBlend|false|
|VkPhysicalDeviceFeatures.inheritedQueries|false|
|VkPhysicalDeviceFeatures.largePoints|false|
|VkPhysicalDeviceFeatures.logicOp|false|
|VkPhysicalDeviceFeatures.multiDrawIndirect|true|
|VkPhysicalDeviceFeatures.multiViewport|false|
|VkPhysicalDeviceFeatures.occlusionQueryPrecise|false|
|VkPhysicalDeviceFeatures.pipelineStatisticsQuery|false|
|VkPhysicalDeviceFeatures.robustBufferAccess|false|
|VkPhysicalDeviceFeatures.sampleRateShading|false|
|VkPhysicalDeviceFeatures.samplerAnisotropy|true|
|VkPhysicalDeviceFeatures.shaderClipDistance|false|
|VkPhysicalDeviceFeatures.shaderCullDistance|false|
|VkPhysicalDeviceFeatures.shaderFloat64|false|
|VkPhysicalDeviceFeatures.shaderImageGatherExtended|false|
|VkPhysicalDeviceFeatures.shaderInt16|false|
|VkPhysicalDeviceFeatures.shaderInt64|false|
|VkPhysicalDeviceFeatures.shaderResourceMinLod|false|
|VkPhysicalDeviceFeatures.shaderResourceResidency|false|
|VkPhysicalDeviceFeatures.shaderSampledImageArrayDynamicIndexing|false|
|VkPhysicalDeviceFeatures.shaderStorageBufferArrayDynamicIndexing|false|
|VkPhysicalDeviceFeatures.shaderStorageImageArrayDynamicIndexing|false|
|VkPhysicalDeviceFeatures.shaderStorageImageExtendedFormats|false|
|VkPhysicalDeviceFeatures.shaderStorageImageMultisample|false|
|VkPhysicalDeviceFeatures.shaderStorageImageReadWithoutFormat|false|
|VkPhysicalDeviceFeatures.shaderStorageImageWriteWithoutFormat|false|
|VkPhysicalDeviceFeatures.shaderTessellationAndGeometryPointSize|false|
|VkPhysicalDeviceFeatures.shaderUniformBufferArrayDynamicIndexing|false|
|VkPhysicalDeviceFeatures.sparseBinding|false|
|VkPhysicalDeviceFeatures.sparseResidency16Samples|false|
|VkPhysicalDeviceFeatures.sparseResidency2Samples|false|
|VkPhysicalDeviceFeatures.sparseResidency4Samples|false|
|VkPhysicalDeviceFeatures.sparseResidency8Samples|false|
|VkPhysicalDeviceFeatures.sparseResidencyAliased|false|
|VkPhysicalDeviceFeatures.sparseResidencyBuffer|false|
|VkPhysicalDeviceFeatures.sparseResidencyImage2D|false|
|VkPhysicalDeviceFeatures.sparseResidencyImage3D|false|
|VkPhysicalDeviceFeatures.tessellationShader|false|
|VkPhysicalDeviceFeatures.textureCompressionASTC_LDR|false|
|VkPhysicalDeviceFeatures.textureCompressionBC|false|
|VkPhysicalDeviceFeatures.textureCompressionETC2|false|
|VkPhysicalDeviceFeatures.variableMultisampleRate|false|
|VkPhysicalDeviceFeatures.vertexPipelineStoresAndAtomics|false|
|VkPhysicalDeviceFeatures.wideLines|false|
|VkPhysicalDeviceMultiDrawFeaturesEXT.multiDraw|true|
|VkPhysicalDeviceVulkan11Features.multiview|false|
|VkPhysicalDeviceVulkan11Features.multiviewGeometryShader|false|
|VkPhysicalDeviceVulkan11Features.multiviewTessellationShader|false|
|VkPhysicalDeviceVulkan11Features.protectedMemory|false|
|VkPhysicalDeviceVulkan11Features.samplerYcbcrConversion|false|
|VkPhysicalDeviceVulkan11Features.shaderDrawParameters|true|
|VkPhysicalDeviceVulkan11Features.storageBuffer16BitAccess|false|
|VkPhysicalDeviceVulkan11Features.storageInputOutput16|false|
|VkPhysicalDeviceVulkan11Features.storagePushConstant16|false|
|VkPhysicalDeviceVulkan11Features.uniformAndStorageBuffer16BitAccess|false|
|VkPhysicalDeviceVulkan11Features.variablePointers|false|
|VkPhysicalDeviceVulkan11Features.variablePointersStorageBuffer|false|
|VkPhysicalDeviceDynamicRenderingFeatures.dynamicRendering|true|
|VkPhysicalDeviceVulkan12Features.bufferDeviceAddress|false|
|VkPhysicalDeviceVulkan12Features.bufferDeviceAddressCaptureReplay|false|
|VkPhysicalDeviceVulkan12Features.bufferDeviceAddressMultiDevice|false|
|VkPhysicalDeviceVulkan12Features.descriptorBindingPartiallyBound|false|
|VkPhysicalDeviceVulkan12Features.descriptorBindingSampledImageUpdateAfterBind|false|
|VkPhysicalDeviceVulkan12Features.descriptorBindingStorageBufferUpdateAfterBind|false|
|VkPhysicalDeviceVulkan12Features.descriptorBindingStorageImageUpdateAfterBind|false|
|VkPhysicalDeviceVulkan12Features.descriptorBindingStorageTexelBufferUpdateAfterBind|false|
|VkPhysicalDeviceVulkan12Features.descriptorBindingUniformBufferUpdateAfterBind|false|
|VkPhysicalDeviceVulkan12Features.descriptorBindingUniformTexelBufferUpdateAfterBind|false|
|VkPhysicalDeviceVulkan12Features.descriptorBindingUpdateUnusedWhilePending|false|
|VkPhysicalDeviceVulkan12Features.descriptorBindingVariableDescriptorCount|false|
|VkPhysicalDeviceVulkan12Features.descriptorIndexing|false|
|VkPhysicalDeviceVulkan12Features.drawIndirectCount|false|
|VkPhysicalDeviceVulkan12Features.hostQueryReset|true|
|VkPhysicalDeviceVulkan12Features.imagelessFramebuffer|false|
|VkPhysicalDeviceVulkan12Features.runtimeDescriptorArray|false|
|VkPhysicalDeviceVulkan12Features.samplerFilterMinmax|false|
|VkPhysicalDeviceVulkan12Features.samplerMirrorClampToEdge|false|
|VkPhysicalDeviceVulkan12Features.scalarBlockLayout|false|
|VkPhysicalDeviceVulkan12Features.separateDepthStencilLayouts|false|
|VkPhysicalDeviceVulkan12Features.shaderBufferInt64Atomics|false|
|VkPhysicalDeviceVulkan12Features.shaderFloat16|false|
|VkPhysicalDeviceVulkan12Features.shaderInputAttachmentArrayDynamicIndexing|false|
|VkPhysicalDeviceVulkan12Features.shaderInputAttachmentArrayNonUniformIndexing|false|
|VkPhysicalDeviceVulkan12Features.shaderInt8|false|
|VkPhysicalDeviceVulkan12Features.shaderOutputLayer|false|
|VkPhysicalDeviceVulkan12Features.shaderOutputViewportIndex|false|
|VkPhysicalDeviceVulkan12Features.shaderSampledImageArrayNonUniformIndexing|false|
|VkPhysicalDeviceVulkan12Features.shaderSharedInt64Atomics|false|
|VkPhysicalDeviceVulkan12Features.shaderStorageBufferArrayNonUniformIndexing|false|
|VkPhysicalDeviceVulkan12Features.shaderStorageImageArrayNonUniformIndexing|false|
|VkPhysicalDeviceVulkan12Features.shaderStorageTexelBufferArrayDynamicIndexing|false|
|VkPhysicalDeviceVulkan12Features.shaderStorageTexelBufferArrayNonUniformIndexing|false|
|VkPhysicalDeviceVulkan12Features.shaderSubgroupExtendedTypes|false|
|VkPhysicalDeviceVulkan12Features.shaderUniformBufferArrayNonUniformIndexing|false|
|VkPhysicalDeviceVulkan12Features.shaderUniformTexelBufferArrayDynamicIndexing|false|
|VkPhysicalDeviceVulkan12Features.shaderUniformTexelBufferArrayNonUniformIndexing|false|
|VkPhysicalDeviceVulkan12Features.storageBuffer8BitAccess|false|
|VkPhysicalDeviceVulkan12Features.storagePushConstant8|false|
|VkPhysicalDeviceVulkan12Features.subgroupBroadcastDynamicId|false|
|VkPhysicalDeviceVulkan12Features.timelineSemaphore|true|
|VkPhysicalDeviceVulkan12Features.uniformAndStorageBuffer8BitAccess|false|
|VkPhysicalDeviceVulkan12Features.uniformBufferStandardLayout|false|
|VkPhysicalDeviceVulkan12Features.vulkanMemoryModel|false|
|VkPhysicalDeviceVulkan12Features.vulkanMemoryModelAvailabilityVisibilityChains|false|
|VkPhysicalDeviceVulkan12Features.vulkanMemoryModelDeviceScope|false|
|VkPhysicalDeviceSynchronization2Features.synchronization2|true|

### 实际请求队列与物理队列族

- requested family=0 count=1 flags=0 priorities=[0.0]
- requested family=2 count=1 flags=0 priorities=[0.0]
- requested family=1 count=1 flags=0 priorities=[0.0]
- supported family=0 flags=0xf count=16 timestampValidBits=64
- supported family=1 flags=0xc count=2 timestampValidBits=64
- supported family=2 flags=0xe count=8 timestampValidBits=64
- supported family=3 flags=0x2c count=1 timestampValidBits=32
- supported family=4 flags=0x4c count=1 timestampValidBits=32
- supported family=5 flags=0x10c count=1 timestampValidBits=64

### OPAQUE_WIN32 物理支持查询

binary semaphore: importable=true exportable=true compatibleHandleTypes=0x2 exportFromImportedHandleTypes=0x2。

图像候选为 2D / optimal / flags=0 / samples=1；usage 是查询组合，不是已经冻结的共享契约。

| VkFormat | usage | VkResult | importable | exportable | dedicatedOnly | compatibleHandleTypes |
|---|---|---|---|---|---|---|
|37|0x5|0|true|true|false|0x2|
|37|0xd|0|true|true|false|0x2|
|37|0xf|0|true|true|false|0x2|
|44|0x5|0|true|true|false|0x2|
|44|0xd|0|true|true|false|0x2|
|44|0xf|0|true|true|false|0x2|
|97|0x5|0|true|true|false|0x2|
|97|0xd|0|true|true|false|0x2|
|97|0xf|0|true|true|false|0x2|

vkCreateDevice VkResult=0 device=0x245f79e9060。

共享输出所需逻辑设备扩展已实际启用：true。

## 交换链创建证据

device=0x245f79e9060 swapchain=0x245f4c9f130 VkResult=0 extent=854x480 format=44 colorSpace=0 usage=0x2 presentMode=0 minImageCount=3 sharingMode=0 preTransform=1 compositeAlpha=1。

## 实际后端与队列

backend=com.mojang.renderpearl.backend.vulkan.VulkanDevice。

LWJGL Vulkan12=true VK_KHR_external_memory_win32=true VK_KHR_external_semaphore_win32=true。

- runtime queue=0x245fa351330 family=0
- runtime queue=0x245f04a4590 family=2
- runtime queue=0x245f416f200 family=1

顺序依次为 graphics、compute、transfer；同句柄表示队列别名。

## 渲染目标观察

size=854x480 color=RGBA8_UNORM depth=D32_FLOAT swapchain=854x480 format=44 images=3 worldLoaded=false。

## 渲染目标观察

size=854x480 color=RGBA8_UNORM depth=D32_FLOAT swapchain=854x480 format=44 images=3 worldLoaded=true。

## 交换链创建证据

device=0x245f79e9060 swapchain=0x2461637d200 VkResult=0 extent=1920x1080 format=44 colorSpace=0 usage=0x2 presentMode=0 minImageCount=3 sharingMode=0 preTransform=1 compositeAlpha=1。

## 渲染目标观察

size=854x480 color=RGBA8_UNORM depth=D32_FLOAT swapchain=1920x1080 format=44 images=3 worldLoaded=true。

## 交换链创建证据

device=0x245f79e9060 swapchain=0x2461637dd20 VkResult=0 extent=1920x1080 format=44 colorSpace=0 usage=0x2 presentMode=0 minImageCount=3 sharingMode=0 preTransform=1 compositeAlpha=1。

## 渲染目标观察

size=1920x1080 color=RGBA8_UNORM depth=D32_FLOAT swapchain=1920x1080 format=44 images=3 worldLoaded=true。

## UI 设备关闭证据

VulkanDevice.close() 正常返回，device=0x245f79e9060；本次没有 Native 共享资源。

## 运行类文件指纹

- `present/UiDeviceCapabilityProbe.class` SHA-256: `97ca5c7d05b998207b9e92ede6ec946b83ec97bd852aa82d52f42b061cd987cb`
- `mixin/VulkanFeatureSetsMixin.class` SHA-256: `8696697b83014ebced465529186b3c44091c7a5900ee7f949d2b46b33590f9dd`
- `hook/mixin/VulkanDeviceCreationProbeMixin.class` SHA-256: `fd0963ba63bbe51004b391a1a0a32d88537068d657632468a51f29ea3a971d5d`
- `hook/mixin/VulkanDeviceLifetimeProbeMixin.class` SHA-256: `431af003752005574cb36b37baa7728ca3e75b63df89636d1fac4ed8d32e589d`
- `hook/mixin/VulkanEncoderProbeMixin.class` SHA-256: `f2cf5766c0497ff3f2e320b948f5b2a1f14203b6bbfa344f047edca013b622b8`
- `hook/mixin/VulkanSurfaceProbeMixin.class` SHA-256: `d8768c3b14f28a333b5f68312031253132565b5192af8f41db605356433d70c3`
- `hook/mixin/UiDeviceFrameProbeMixin.class` SHA-256: `6e31acb3b6a07158bbb679596b7541a7e2685aa0333a4b18728faea6a0554ee9`

## 首三个 present 的真实编码器顺序

```text
encoder.execute commandBuffer=245f7e88080
encoder.wait semaphore=245f285c2a0 value=0 stage=65536
encoder.execute commandBuffer=245f81b1d50
encoder.signal semaphore=245f8072800 value=0 stage=4096
surface.blit.return
encoder.signal semaphore=245f285c3d0 value=2 stage=65536
encoder.execute commandBuffer=245f5019860
encoder.submit.return
surface.present.return
encoder.wait semaphore=245f285caf0 value=0 stage=65536
encoder.execute commandBuffer=245f50200a0
encoder.signal semaphore=245f8072a60 value=0 stage=4096
surface.blit.return
encoder.signal semaphore=245f285c3d0 value=3 stage=65536
encoder.execute commandBuffer=245f7e88080
encoder.submit.return
surface.present.return
encoder.wait semaphore=245f285c2a0 value=0 stage=65536
encoder.execute commandBuffer=245f81b03a0
encoder.signal semaphore=245f8072930 value=0 stage=4096
surface.blit.return
encoder.signal semaphore=245f285c3d0 value=4 stage=65536
encoder.execute commandBuffer=245f5019860
encoder.submit.return
surface.present.return
```

操作成功返回计数（报告写出时快照，非 GPU 完成证明）：{encoder.execute=7, encoder.signal=6, encoder.submit.return=3, encoder.wait=3, surface.blit.return=3, surface.present.return=3}。

静态提交关系与所有权设计见 [全场景矩阵](p0-ownership-matrix.md)。规范依据见 [探针说明](ui-device-probe.md)。
