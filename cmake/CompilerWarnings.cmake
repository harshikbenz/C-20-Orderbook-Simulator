# Strict warnings for project-owned targets (third-party code is built without them).
function(lob_set_project_warnings target)
  set(warnings
      -Wall
      -Wextra
      -Wpedantic
      -Wshadow
      -Wconversion
      -Wsign-conversion
      -Wold-style-cast
      -Wnon-virtual-dtor
      -Woverloaded-virtual
      -Wcast-align
      -Wdouble-promotion
      -Wimplicit-fallthrough
      -Wformat=2)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    list(APPEND warnings -Wmisleading-indentation -Wduplicated-cond -Wlogical-op)
  endif()
  # GCC and clang 18 report a designated initializer that leaves out a member under -Wextra;
  # newer clang (Apple clang included) moved that to its own flag, so ask for it where it exists.
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag(-Wmissing-designated-field-initializers
                          LOB_HAS_MISSING_DESIGNATED_FIELD_INITIALIZERS)
  if(LOB_HAS_MISSING_DESIGNATED_FIELD_INITIALIZERS)
    list(APPEND warnings -Wmissing-designated-field-initializers)
  endif()
  if(LOB_WARNINGS_AS_ERRORS)
    list(APPEND warnings -Werror)
  endif()
  target_compile_options(${target} PRIVATE ${warnings})
endfunction()
