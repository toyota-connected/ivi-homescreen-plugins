add_executable(video_player_linux_discovery_test
        media_discovery_test.cc
        ../../media_discovery.cc
)
target_compile_definitions(video_player_linux_discovery_test PRIVATE
        VIDEO_PLAYER_TEST_MEDIA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../media")
target_include_directories(video_player_linux_discovery_test PRIVATE
        ../..
        $<TARGET_PROPERTY:platform_homescreen,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(video_player_linux_discovery_test PRIVATE
        PkgConfig::GST
        toolchain::toolchain
        gtest
)
ihs_target_add_logging(video_player_linux_discovery_test)
add_sanitizers(video_player_linux_discovery_test)
add_test(NAME video_player_linux_discovery_test
        COMMAND video_player_linux_discovery_test)
