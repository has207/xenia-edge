add_library(xenia-kernel STATIC)
xe_platform_sources(xenia-kernel ${CMAKE_CURRENT_SOURCE_DIR} RECURSIVE)
target_compile_definitions(xenia-kernel PRIVATE WITH_GZFILEOP)
if(XE_TARGET_X86_64)
  target_compile_definitions(xenia-kernel PRIVATE
    X86_FEATURES
    X86_HAVE_XSAVE_INTRIN
    X86_SSE2
    X86_SSSE3
    X86_SSE42
    X86_AVX2
    X86_AVX512
    X86_AVX512VNNI
    X86_PCLMULQDQ_CRC
    X86_VPCLMULQDQ_CRC
    _WINSOCK_DEPRECATED_NO_WARNINGS
  )
endif()
target_link_libraries(xenia-kernel PUBLIC
  asio fmt mbedtls zlib-ng pugixml xenia-apu xenia-base xenia-cpu
  xenia-helper-sdl xenia-hid xenia-net xenia-vfs
)
if(WIN32)
  target_link_libraries(xenia-kernel PUBLIC winhttp)
endif()
# The picture of a profile without one is the app icon xenia-ui embeds.
target_include_directories(xenia-kernel PRIVATE
  $<TARGET_PROPERTY:xenia-ui,BINARY_DIR>)
xe_target_defaults(xenia-kernel)

# What files titles kept on Live and where to download them.
xe_embed_compressed_bundle(xenia-kernel
    "${PROJECT_SOURCE_DIR}/build/data_repos/xstorage/xstorage.json" xstorage)

if(XENIA_BUILD_TESTS)
  set(CMAKE_FOLDER "tests")
  add_subdirectory(testing)
endif()
