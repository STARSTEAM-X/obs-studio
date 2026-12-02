if(SSX_CLOUD_URL)
  find_package(nlohmann_json 3.11 REQUIRED)

  target_sources(
    obs-studio
    PRIVATE
      cloud-sync/CloudSyncClient.cpp
      cloud-sync/CloudSyncClient.hpp
      cloud-sync/CloudSyncCore.cpp
      cloud-sync/CloudSyncCore.hpp
      cloud-sync/CloudSyncBackup.cpp
      cloud-sync/CloudSyncRestore.cpp
      cloud-sync/CloudSyncUI.cpp
      cloud-sync/CloudSyncUI.hpp
  )
  target_compile_definitions(obs-studio PRIVATE SSX_CLOUD_URL="${SSX_CLOUD_URL}")
  target_link_libraries(obs-studio PRIVATE nlohmann_json::nlohmann_json)
  if(OS_WINDOWS)
    target_link_libraries(obs-studio PRIVATE bcrypt)
  endif()

  target_enable_feature(obs-studio "SSX Cloud backup" SSX_CLOUD_ENABLED)

  if(ENABLE_UNIT_TESTS)
    enable_testing() # frontend-scoped: run ctest with --test-dir <build>/frontend
    add_subdirectory(cloud-sync/tests)
  endif()
else()
  target_disable_feature(obs-studio "SSX Cloud backup")
endif()
