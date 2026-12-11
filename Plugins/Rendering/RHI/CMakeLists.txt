# Anonymous RHI plugin: a single Vulkan 1.3 Core backend (Desktop / HighEnd feature levels).
# The hardware baseline is Vulkan 1.3 Core with Dynamic Rendering + Synchronization2 available
# unconditionally; there is no legacy render-pass or Vulkan 1.1 compatibility path.
#
# Third-party isolation is a build-level guarantee here, not a convention:
#   - `Vulkan::Vulkan` is linked PRIVATE, so no consumer inherits the import library;
#   - `vulkan/vulkan.h`, `vma/vk_mem_alloc.h` and `Windows.h` only ever appear under Private/;
#   - `Public/RHI/IRHI.h` stays zero-third-party (only `Core/` + the C++ standard library).
# The generated `RHI.Interfaces` target (created by maho_add_plugin) carries include paths only, so
# consuming RHI never puts `RHI.dll` into a PE import table.
find_package(Vulkan REQUIRED)

maho_add_plugin(
	NAME RHI
	TYPE Runtime
	HEADERS
		Public/RHI/IRHI.h
		# W0-1: the header-only deferred-destroy queue. Public and dependency-free on purpose: a plugin
		# that retires a handle through it names only this header, never `RHI.lib`.
		Public/RHI/RHIDeferredDestroy.h
	SOURCES
		Private/VulkanContext.cpp
		Private/VulkanSwapchain.cpp
		Private/VulkanResources.cpp
		# F5r: the prewarm catalog / demand queue (pure bookkeeping, no Vulkan call of its own; the
		# creation it drives goes through VulkanResources.cpp's one pipeline-creation path).
		Private/VulkanPipelinePrewarm.cpp
		Private/VulkanCommandList.cpp
		Private/VulkanRHIModule.cpp
	PRIVATE_DEPS
		Platform.Interfaces
		Config.Interfaces
		Log.Interfaces
)

target_link_libraries(RHI PRIVATE Vulkan::Vulkan)

if(WIN32)
	target_compile_definitions(RHI PRIVATE
		VK_USE_PLATFORM_WIN32_KHR=1
		WIN32_LEAN_AND_MEAN
		NOMINMAX
	)
endif()