add_library(plugin_comp_region STATIC
        comp_region.cc
        comp_region.h
        comp_region_plugin_c_api.cc
)

target_include_directories(plugin_comp_region PRIVATE include)

# The shell includes "plugins/comp_region/comp_region.h" (flutter_view.h), so
# export the plugins repo root to anything linking this target.
target_include_directories(plugin_comp_region PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../..)

target_link_libraries(plugin_comp_region PUBLIC platform_homescreen flutter)
