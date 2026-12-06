cmake_minimum_required (VERSION 3.12)

project ("LLAP")

add_executable (LLAP "LLAP.cpp" "disruptor.h" "SPSCDisruptor.cpp" "audio_engine.h")

target_compile_features(LLAP PRIVATE cxx_std_20)

include(CTest)
if (BUILD_TESTING)
  find_package(Threads REQUIRED)

  add_executable(spsc_disruptor_tests tests/spsc_disruptor_tests.cpp)
  add_executable(audio_engine_tests tests/audio_engine_tests.cpp)

  foreach(test_target IN ITEMS spsc_disruptor_tests audio_engine_tests)
    target_compile_features(${test_target} PRIVATE cxx_std_20)
    target_include_directories(${test_target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(${test_target} PRIVATE Threads::Threads)
  endforeach()

  # Exercise the real callback thread without accessing hardware or playing sound.
  target_compile_definitions(audio_engine_tests PRIVATE
    MA_ENABLE_ONLY_SPECIFIC_BACKENDS MA_ENABLE_NULL)
  target_link_libraries(audio_engine_tests PRIVATE ${CMAKE_DL_LIBS})

  foreach(test_case IN ITEMS empty fifo capacity wraparound move_only lifetime
                             concurrent_small concurrent_audio)
    add_test(NAME spsc.${test_case} COMMAND spsc_disruptor_tests ${test_case})
    set_tests_properties(spsc.${test_case} PROPERTIES TIMEOUT 30)
  endforeach()

  foreach(test_case IN ITEMS consumes_samples restart destruction_running)
    add_test(NAME audio.${test_case} COMMAND audio_engine_tests ${test_case})
    set_tests_properties(audio.${test_case} PROPERTIES TIMEOUT 30)
  endforeach()
endif()

# Optional micro-benchmarks comparing SPSCDisruptor against mutex-based queues.
# Linux only for now (uses pthread_setaffinity_np to pin threads).
option(BUILD_BENCHMARKS "Build the SPSC queue benchmarks" OFF)
if (BUILD_BENCHMARKS)
  find_package(Threads REQUIRED)
  add_executable(spsc_bench benchmarks/spsc_bench.cpp)
  target_compile_features(spsc_bench PRIVATE cxx_std_20)
  target_include_directories(spsc_bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(spsc_bench PRIVATE Threads::Threads)
endif()
