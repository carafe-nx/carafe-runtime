if(NOT CARAFE_ENABLE_OVERLAY)
    return()
endif()

add_executable(test_overlay test_overlay.c)
target_link_libraries(test_overlay PRIVATE carafe_core carafe_extension_overlay)
add_test(NAME carafe_overlay COMMAND test_overlay)
