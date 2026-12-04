include_guard(GLOBAL)

set(CARAFE_WINE_UNIX_ABI_INCLUDE_DIR "${CMAKE_CURRENT_LIST_DIR}/headers")

add_library(carafe_wine_unix::abi INTERFACE IMPORTED GLOBAL)
set_target_properties(carafe_wine_unix::abi PROPERTIES INTERFACE_INCLUDE_DIRECTORIES
    "${CARAFE_WINE_UNIX_ABI_INCLUDE_DIR};${CARAFE_WINE_UNIX_ABI_INCLUDE_DIR}/dlls/ntdll;${CARAFE_WINE_UNIX_ABI_INCLUDE_DIR}/dlls/win32u;${CMAKE_CURRENT_LIST_DIR}/source/include;${CMAKE_CURRENT_LIST_DIR}/obj/include"
)

foreach(archive IN ITEMS ntdll_unix win32u gpu_unix crypt32_unix)
    add_library(carafe_wine_unix::${archive} STATIC IMPORTED GLOBAL)
    set_target_properties(carafe_wine_unix::${archive} PROPERTIES
        IMPORTED_LOCATION "${CMAKE_CURRENT_LIST_DIR}/libcarafe_wine_${archive}.a"
    )
endforeach()

add_library(carafe_wine_unix::frontend INTERFACE IMPORTED GLOBAL)
set_target_properties(carafe_wine_unix::frontend PROPERTIES
    INTERFACE_LINK_LIBRARIES
        "carafe_wine_unix::abi;-Wl,--start-group;carafe_wine_unix::ntdll_unix;carafe_wine_unix::win32u;carafe_wine_unix::gpu_unix;carafe_wine_unix::crypt32_unix;-Wl,--end-group"
)

foreach(module IN ITEMS opengl32 winevulkan crypt32)
    foreach(symbol IN ITEMS unix_funcs wow64_unix_funcs wow64_unix_count)
        set_property(TARGET carafe_wine_unix::frontend APPEND PROPERTY
            INTERFACE_LINK_OPTIONS "LINKER:-u,wine_nx_${module}_${symbol}"
        )
    endforeach()
endforeach()
