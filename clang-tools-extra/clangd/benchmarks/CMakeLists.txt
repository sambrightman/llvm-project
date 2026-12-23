if(CLANGD_DECISION_FOREST)
  add_subdirectory(CompletionModel)
endif()

set(LLVM_LINK_COMPONENTS
  Support
  )

add_benchmark(IndexBenchmark IndexBenchmark.cpp PARTIAL_SOURCES_INTENDED)

target_link_libraries(IndexBenchmark
  PRIVATE
  clangDaemon
  )

add_benchmark(BackgroundIndexBenchmark BackgroundIndexBenchmark.cpp PARTIAL_SOURCES_INTENDED)

target_link_libraries(BackgroundIndexBenchmark
  PRIVATE
  clangDaemon
  )

clang_target_link_libraries(BackgroundIndexBenchmark
  PRIVATE
  clangBasic
  clangTooling
  )
