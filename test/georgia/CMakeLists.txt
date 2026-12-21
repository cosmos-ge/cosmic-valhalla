if(PROJECT_NAME STREQUAL "valhalla_georgia")
  find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
else()
  find_package(Python3 3.11 QUIET COMPONENTS Interpreter)
endif()
if(Python3_Interpreter_FOUND AND TARGET valhalla_georgia)
  foreach(suite acceptance refusals network fixes bends corridors windows limits cycles timed oracle dense overlays)
    add_test(NAME georgia_${suite}
             COMMAND Python3::Interpreter -B ${CMAKE_CURRENT_SOURCE_DIR}/${suite}.py
                     $<TARGET_FILE:valhalla_georgia>)
  endforeach()
  add_test(NAME georgia_traffic_inputs
           COMMAND Python3::Interpreter -B ${CMAKE_CURRENT_SOURCE_DIR}/traffic_inputs.py)
  get_target_property(georgia_cli_flags valhalla_georgia COMPILE_DEFINITIONS)
  if("GEORGIA_OPENSSL=1" IN_LIST georgia_cli_flags)
    add_test(NAME georgia_traffic
             COMMAND Python3::Interpreter -B ${CMAKE_CURRENT_SOURCE_DIR}/traffic.py
                     $<TARGET_FILE:valhalla_georgia>)
    add_custom_target(run-georgia-scaling
      COMMAND Python3::Interpreter -B ${CMAKE_CURRENT_SOURCE_DIR}/scaling.py
              $<TARGET_FILE:valhalla_georgia>
      DEPENDS valhalla_georgia
      USES_TERMINAL
      VERBATIM)
    add_custom_target(run-georgia-approaches
      COMMAND Python3::Interpreter -B ${CMAKE_CURRENT_SOURCE_DIR}/approaches.py
              $<TARGET_FILE:valhalla_georgia>
      DEPENDS valhalla_georgia
      USES_TERMINAL
      VERBATIM)
  else()
    message(STATUS "OpenSSL Crypto absent. Traffic CLI digest tests unavailable.")
  endif()
  add_test(NAME georgia_indexed_oracle
           COMMAND Python3::Interpreter -B ${CMAKE_CURRENT_SOURCE_DIR}/oracle.py
                   $<TARGET_FILE:valhalla_georgia> --indexed)
elseif(TARGET valhalla_georgia)
  message(STATUS "Georgia CLI tests require Python 3.11 or later. Only native tests will run.")
endif()

find_package(Threads REQUIRED)
if(PROJECT_NAME STREQUAL "valhalla_georgia")
  set(georgia_library valhalla-georgia)
else()
  set(georgia_library valhalla $<$<BOOL:${ENABLE_COVERAGE}>:gcov>)
  set(georgia_exclude EXCLUDE_FROM_ALL)
endif()
add_executable(georgia_offline ${georgia_exclude} offline.cc)
target_link_libraries(georgia_offline PRIVATE ${georgia_library} Threads::Threads)
add_test(NAME georgia_offline COMMAND georgia_offline ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/vake.json)
add_executable(georgia_c_api ${georgia_exclude} offline.c)
set_target_properties(georgia_c_api PROPERTIES LINKER_LANGUAGE CXX)
target_link_libraries(georgia_c_api PRIVATE ${georgia_library})
add_test(NAME georgia_c_api COMMAND georgia_c_api)
add_custom_target(run-georgia
  COMMAND ${CMAKE_CTEST_COMMAND} -C "$<CONFIG>" --output-on-failure -R "^georgia_"
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  DEPENDS georgia_offline georgia_c_api
  VERBATIM)
if(TARGET valhalla_georgia)
  add_dependencies(run-georgia valhalla_georgia)
endif()
