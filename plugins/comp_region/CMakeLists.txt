add_library(plugin_comp_region STATIC
        comp_region.cc
        comp_region.h
        comp_region_plugin_c_api.cc
)

target_include_directories(plugin_comp_region PRIVATE include)

target_link_libraries(plugin_comp_region PUBLIC platform_homescreen flutter)
