xe_test_suite(xenia-app-tests ${CMAKE_CURRENT_SOURCE_DIR}
  LINKS fmt xenia-base
)
# The app is an executable, so its tested sources build into the suite.
target_sources(xenia-app-tests PRIVATE
  ${PROJECT_SOURCE_DIR}/src/xenia/app/app_update.cc
)
target_include_directories(xenia-app-tests PRIVATE
    "${PROJECT_SOURCE_DIR}/third_party/rapidjson/include")
