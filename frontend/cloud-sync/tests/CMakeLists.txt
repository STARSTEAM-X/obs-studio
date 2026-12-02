find_package(nlohmann_json 3.11 REQUIRED)

add_executable(cloud-sync-core-test cloud-sync-core-test.cpp ../CloudSyncCore.cpp)
target_include_directories(cloud-sync-core-test PRIVATE ..)
target_compile_features(cloud-sync-core-test PRIVATE cxx_std_17)
target_link_libraries(cloud-sync-core-test PRIVATE nlohmann_json::nlohmann_json)
if(WIN32)
  target_link_libraries(cloud-sync-core-test PRIVATE bcrypt)
endif()

add_test(NAME cloud-sync-core COMMAND cloud-sync-core-test)
