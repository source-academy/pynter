#ifndef PYNTER_H
#define PYNTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pynter/layout.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  pynter_type_undefined = 1,
  pynter_type_none = 2,
  pynter_type_boolean = 3,
  pynter_type_integer = 4,
  pynter_type_float = 5,
  pynter_type_string = 6,
  pynter_type_array = 7,
  pynter_type_function = 8,
  pynter_type_complex = 9
} pynter_type_t;

typedef enum {
  pynter_fault_none = 0,
  pynter_fault_out_of_memory = 1,
  pynter_fault_type = 2,
  pynter_fault_divide_by_zero = 3,
  pynter_fault_stack_overflow = 4,
  pynter_fault_stack_underflow = 5,
  pynter_fault_uninitialised_load = 6,
  pynter_fault_invalid_load = 7,
  pynter_fault_invalid_program = 8,
  pynter_fault_internal_error = 9,
  pynter_fault_function_arity = 10,
  pynter_fault_program_error = 11,
  pynter_fault_uninitialised_heap = 12,
  pynter_fault_stopped = 13,
  // Python `ValueError`: argument has the right type but an out-of-domain
  // value (e.g. math_sqrt(-1), math_acos(2)) — distinct from pynter_fault_type
  // (Python `TypeError`, wrong type entirely), mirroring CPython's own
  // ValueError/TypeError split for the math module's domain checks.
  pynter_fault_value_error = 14,
  // Python `IndexError`: a list subscript (read or write) outside
  // -len(list)..len(list)-1 after negative-index wraparound — see
  // pop_array_args in vm.c, and py-slang issue #299.
  pynter_fault_index_error = 15
} pynter_fault_t;

/**
 * The result of a program.
 *
 * float_value is a double, and object_value 64 bits wide, with the default
 * 64-bit NaN-boxing; with PYNTER_NANBOX32, a float and 32 bits (see
 * layout.h). So, with the default layout, the union starts at offset 8, not 4.
 * object_value holds the bits of the NaN-box of a heap object (an array,
 * function or complex number) and is valid until the next run.
 */
typedef struct {
  pynter_type_t type;
  union {
    bool boolean_value;
    int32_t integer_value;
    sifloat_t float_value;
    const char *string_value;
    sinanbox_bits_t object_value;
  };
} pynter_value_t;

/**
 * Runs a program.
 *
 * This is the main entrypoint for programs using the Pynter VM as a library.
 */
pynter_fault_t pynter_run(const unsigned char *code, const size_t code_size, pynter_value_t *result);

/**
 * Runs the next program of a session: its globals are those that earlier programs of the session
 * left. The first call after pynter_setup_heap, pynter_session_end or pynter_run starts a session.
 *
 * All the programs of a session lie in one buffer, which must not move or change before the session
 * ends, because values on the heap point into it. The program to run starts `offset` bytes into the
 * buffer (a multiple of 4) and ends at `end`, and its addresses count from the start of the buffer.
 * A global has the same index in every program of the session.
 *
 * A fault leaves the globals as they were at that moment, and the session can be continued.
 */
pynter_fault_t pynter_session_run(const unsigned char *code, size_t offset, size_t end, pynter_value_t *result);

/**
 * Ends the session, so that the next pynter_session_run starts one.
 */
void pynter_session_end(void);

/**
 * Where the last run faulted: at index 0 the offset of the faulting instruction, and after it, innermost
 * first, an offset inside the call instruction of each function that led there. Offsets are in bytes
 * from the start of the program buffer. Each is listed once, so that recursion does not crowd out its
 * callers. Returns -1 past the last one. A stopped run lists none.
 */
int32_t pynter_fault_offset(unsigned int index);

/**
 * Set up the heap.
 *
 * This function is a no-op if PYNTER_STATIC_HEAP is defined.
 */
void pynter_setup_heap(void *heap, size_t size);

/**
 * Stops the currently running program.
 *
 * This function stops the currently running program.
*/

void pynter_stop(void);

/**
 * The type of a string printer function.
 *
 * A newline should not be appended by the function.
 */
typedef void (*pynter_printfn_string)(const char *str, bool is_error);

/**
 * The type of an integer printer function.
 *
 * A newline should not be appended by the function.
 */
typedef void (*pynter_printfn_integer)(int32_t value, bool is_error);

/**
 * The type of a float printer function.
 *
 * A newline should not be appended by the function.
 */
typedef void (*pynter_printfn_float)(sifloat_t value, bool is_error);

/**
 * The type of a printer flush function.
 *
 * This function should flush any prints buffered from previous calls to the
 * printer functions. If printing to the console, this function might just
 * print a newline, for example.
 */
typedef void (*pynter_printfn_flush)(bool is_error);

extern pynter_printfn_string pynter_printer_string;
extern pynter_printfn_integer pynter_printer_integer;
extern pynter_printfn_float pynter_printer_float;
extern pynter_printfn_flush pynter_printer_flush;

#ifdef __cplusplus
}
#endif

#endif
