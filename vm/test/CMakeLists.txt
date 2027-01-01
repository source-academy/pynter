cmake_minimum_required(VERSION 3.10)

project(vm_test C)

# The expected output of some programs depends on the NaN-box layout; those have
# a name.out for the default 64-bit layout and a name.out32 for PYNTER_NANBOX32.
if(PYNTER_NANBOX32)
  set(layout nanbox32)
else()
  set(layout nanbox64)
endif()

macro(add_run_test name)
  add_test(NAME "run_${name}" COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/run_test.sh" "${runner_BINARY_DIR}/runner" "${CMAKE_CURRENT_SOURCE_DIR}/../../test_programs/${name}" "${layout}")
endmacro()

macro(add_run_stderr_test name)
  add_test(NAME "run_${name}" COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/run_test_stderr.sh" "${runner_BINARY_DIR}/runner" "${CMAKE_CURRENT_SOURCE_DIR}/../../test_programs/${name}")
endmacro()

add_run_test(return_1)
add_run_test(multiply_21_and_2)
add_run_test(fact_recursive)
add_run_test(fact_iterative)
add_run_test(fact_iterative_34)
add_run_test(string_compare)
add_run_test(string_concat)
add_run_test(string_concat_compare)
add_run_test(fact_iterative_5000)
add_run_test(sum_iterative_10000000)
add_run_test(internal_function)
add_run_test(force_marksweep)
add_run_test(gc_held_values)
add_run_test(inf_minus_inf)

add_run_test(prim_is_function_stream)
# prim_math compares the results of the math functions bit for bit with those of
# JavaScript's Math. That holds once they are rounded to single precision, but
# not in double precision, where the libm of the test machine can differ from
# V8's in the last bit (e.g. asin(0.5)). prim_math_lax compares with a
# tolerance, in every layout.
if(NOT ${PYNTER_TEST_SHORT_DOUBLE} AND PYNTER_NANBOX32)
  add_run_test(prim_math)
endif()
add_run_test(prim_math_lax)
add_run_test(prim_display_number)
add_run_test(prim_display_float)
add_run_test(prim_display_singletons)
add_run_test(prim_display_string)
add_run_test(prim_display_more)
add_run_test(prim_pair)
add_run_test(prim_list)
add_run_test(prim_set_pair)
add_run_test(prim_accumulate)
add_run_test(prim_enum_list)
add_run_test(prim_enum_stream)
add_run_test(prim_integers_from)
add_run_test(prim_max_min_bool)

add_run_test(value_prim)
add_run_test(more_arithmetic)
add_run_test(no_uninitialised_load)
# Unbounded recursion (def f(n): return 1 + f(n + 1); print(f(0)), compiled by py-slang) ends in the fault
# stack overflow, which the runner names as Python's RecursionError, and not in a crash.
add_run_test(stack_overflow)

add_run_test(prim_display)
add_run_test(prim_error)
add_run_test(hello_world)

add_executable(session_test session_test.c)
target_link_libraries(session_test pynter)
set(session "${CMAKE_CURRENT_SOURCE_DIR}/../../test_programs/session")
add_test(NAME run_session COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/run_session_test.sh" "$<TARGET_FILE:session_test>" "${session}")

add_executable(session_result_test session_result_test.c)
target_link_libraries(session_result_test pynter)
add_test(NAME run_session_result COMMAND session_result_test)

add_executable(fault_offset_test fault_offset_test.c)
target_link_libraries(fault_offset_test pynter)
add_test(NAME run_fault_offset COMMAND fault_offset_test)
