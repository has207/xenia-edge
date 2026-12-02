add_library(xenia-net STATIC)
xe_platform_sources(xenia-net ${CMAKE_CURRENT_SOURCE_DIR})
xe_platform_sources(xenia-net ${CMAKE_CURRENT_SOURCE_DIR}/nostr)
target_link_libraries(xenia-net PUBLIC mbedtls xenia-base
  PRIVATE asio juice miniupnpc secp256k1)
if(WIN32)
  target_link_libraries(xenia-net PRIVATE crypt32 iphlpapi)
endif()
xe_target_defaults(xenia-net)

if(XENIA_BUILD_TESTS)
  add_subdirectory(testing)
  add_subdirectory(nostr/testing)
endif()
