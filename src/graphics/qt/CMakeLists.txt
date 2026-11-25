# Qt-based renderers (GUI only). The Vulkan view needs Qt built with Vulkan
# support (official Qt binaries are) and the Vulkan headers; the Vulkan loader
# itself is provided by the GPU driver at runtime.
set(CMAKE_AUTOMOC ON)

set(PS5V_GFX_QT_SOURCES
    RenderView.h
    SoftwareRenderView.h
    SoftwareRenderView.cpp)

if(PS5V_HAS_VULKAN)
    list(APPEND PS5V_GFX_QT_SOURCES VulkanRenderView.h VulkanRenderView.cpp)
else()
    list(APPEND PS5V_GFX_QT_SOURCES RenderViewSoftwareOnly.cpp)
endif()

add_library(ps5v_graphics_qt STATIC ${PS5V_GFX_QT_SOURCES})
target_link_libraries(ps5v_graphics_qt PUBLIC ps5v_graphics_base Qt6::Gui Qt6::Widgets)
target_include_directories(ps5v_graphics_qt PRIVATE ${CMAKE_SOURCE_DIR}/src)
ps5v_set_warnings(ps5v_graphics_qt)
