  cmake_minimum_required(VERSION 3.20)

project(CoreBalancer LANGUAGES CXX)

enable_testing()

option(COREBALANCER_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(COREBALANCER_ENABLE_COVERAGE "Enable GCC coverage instrumentation" OFF)
option(COREBALANCER_ENABLE_SANITIZERS "Enable GCC AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
  add_compile_options(/W4 /permissive-)
else()
  add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    if (NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_options(-O2)
  endif()
    if(COREBALANCER_WARNINGS_AS_ERRORS)
    if(MSVC)
      add_compile_options(/WX)
    else()
      add_compile_options(-Werror)
    endif()
  endif()
    if(COREBALANCER_ENABLE_COVERAGE)
      if(MSVC)
        message(WARNING "GCC coverage instrumentation is not configured for MSVC")
      else()
        add_compile_options(--coverage)
        add_link_options(--coverage)
      endif()
    endif()
    if(COREBALANCER_ENABLE_SANITIZERS)
      if(MSVC)
        message(WARNING "GCC sanitizer instrumentation is not configured for MSVC")
      else()
        add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address,undefined)
      endif()
    endif()
endif()

add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX
  _WIN32_WINNT=0x0A0000 PSAPI_VERSION=1)

set(COREBALANCER_CORE_SOURCES
  src/analysis/pressure_analyzer.cpp
  src/analysis/intervention_evaluation.cpp
  src/decision/decision_engine.cpp
  src/decision/adaptive_cpu_policy.cpp
  src/cli/options.cpp
  src/cli/process_report.cpp
  src/cli/pressure_report.cpp
  src/cli/decision_report.cpp
  src/monitoring/foreground_sampler.cpp
  src/monitoring/diagnostics.cpp
  src/monitoring/monitoring_session.cpp
  src/monitoring/pdh_session.cpp
  src/monitoring/system_sampler.cpp
  src/monitoring/process_history.cpp
  src/monitoring/process_sampler.cpp
  src/monitoring/responsiveness_probe.cpp
  src/execution/executor_policy.cpp
  src/execution/action_journal.cpp
  src/execution/process_identity.cpp
  src/execution/execution_controller.cpp
  src/execution/recovery_watchdog.cpp
)

add_library(corebalancer_core STATIC ${COREBALANCER_CORE_SOURCES})
target_include_directories(corebalancer_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_link_libraries(corebalancer_core PUBLIC pdh psapi user32 advapi32)

add_executable(corebalancer
  src/main.cpp
  src/cli/report.cpp
  src/cli/diagnostics_export.cpp
)
target_link_libraries(corebalancer PRIVATE corebalancer_core)
set_target_properties(corebalancer PROPERTIES
  CXX_UNICODE_ENTRY_POINT true
)
if(NOT MSVC)
  target_link_options(corebalancer PRIVATE -municode)
endif()

add_executable(corebalancer_tests
  tests/test_main.cpp
  tests/pressure_tests.cpp
  tests/decision_tests.cpp
  tests/reliability_tests.cpp
  tests/phase4_tests.cpp
)
target_link_libraries(corebalancer_tests PRIVATE corebalancer_core)

add_executable(corebalancer_lease_tests
  tests/lease/test_main.cpp
  tests/lease/lease_model_tests.cpp
  tests/lease/priority_lease.cpp
  tests/lease/owned_worker.cpp
)
target_link_libraries(corebalancer_lease_tests PRIVATE corebalancer_core)
if(WIN32)
  target_link_libraries(corebalancer_lease_tests PRIVATE user32 advapi32)
endif()

add_executable(corebalancer_test_recovery_watchdog
  tests/lease/recovery_watchdog_main.cpp
)
target_link_libraries(corebalancer_test_recovery_watchdog PRIVATE corebalancer_core)
set_target_properties(corebalancer_test_recovery_watchdog PROPERTIES
  CXX_UNICODE_ENTRY_POINT true
)
if(NOT MSVC)
  target_link_options(corebalancer_test_recovery_watchdog PRIVATE -municode)
endif()

add_executable(corebalancer_native_recovery_tests
  tests/lease/native_recovery_integration.cpp
)
target_link_libraries(corebalancer_native_recovery_tests PRIVATE corebalancer_core)
set_target_properties(corebalancer_native_recovery_tests PROPERTIES
  CXX_UNICODE_ENTRY_POINT true
)
if(NOT MSVC)
  target_link_options(corebalancer_native_recovery_tests PRIVATE -municode)
endif()

if(WIN32)
  add_executable(corebalancer_phase4r3_experiment
    benchmarks/phase4r3_experiment.cpp
  )
  target_link_libraries(corebalancer_phase4r3_experiment PRIVATE corebalancer_core psapi)
  target_compile_definitions(corebalancer_phase4r3_experiment PRIVATE
    COREBALANCER_BUILD_TYPE="$<CONFIG>"
  )
  set_target_properties(corebalancer_phase4r3_experiment PROPERTIES
    CXX_UNICODE_ENTRY_POINT true
  )
  if(NOT MSVC)
    target_link_options(corebalancer_phase4r3_experiment PRIVATE -municode)
  endif()
endif()

add_test(NAME corebalancer-deterministic COMMAND corebalancer_tests)
add_test(NAME corebalancer-windows-integration COMMAND corebalancer_tests --windows-integration)
add_test(NAME corebalancer-decision-windows-integration COMMAND corebalancer_tests --decision-windows-integration)
add_test(NAME corebalancer-owned-worker-synthetic COMMAND corebalancer_lease_tests --synthetic)
add_test(NAME corebalancer-owned-worker-controller COMMAND corebalancer_lease_tests --owned-worker-test)
set_tests_properties(corebalancer-owned-worker-controller PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME corebalancer-independent-native-recovery
  COMMAND corebalancer_native_recovery_tests $<TARGET_FILE:corebalancer_test_recovery_watchdog>)
set_tests_properties(corebalancer-independent-native-recovery PROPERTIES TIMEOUT 60)

if(WIN32)
  add_test(NAME corebalancer-adaptive-native-checkpoints
    COMMAND corebalancer_phase4r3_experiment --test-adaptive-native $<TARGET_FILE:corebalancer_test_recovery_watchdog>)
  set_tests_properties(corebalancer-adaptive-native-checkpoints PROPERTIES TIMEOUT 40 SKIP_RETURN_CODE 77)
endif()
