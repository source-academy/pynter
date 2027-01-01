#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include <emscripten.h>

#include <pynter/nanbox.h>
#include <pynter/display.h>
#include <pynter.h>

static char *heap = NULL;

static const char *fault_names[] = {
  "no fault",
  "out of memory",
  "type error",
  "divide by zero",
  "RecursionError: maximum recursion depth exceeded", // stack overflow: what Python (and py-slang) call it
  "stack underflow",
  "uninitialised load",
  "invalid load",
  "invalid program",
  "internal error",
  "incorrect function arity",
  "program called error()",
  "uninitialised heap",
  "stopped",
  "value error",
  "index error"
};

static const char *type_names[] = {
  "unknown",
  "undefined",
  "none",
  "boolean",
  "integer",
  "float",
  "string",
  "array",
  "function",
  "complex"
};

void display_object_result(pynter_value_t *res, _Bool is_error) {
  if (res->type == pynter_type_array || res->type == pynter_type_function || res->type == pynter_type_complex) {
    sinanbox_t arr = NANBOX_WITH_BITS(res->object_value);
    sidisplay_nanbox(arr, is_error);
  }
}

static void print_string(const char *s, bool is_error) {
  fprintf(is_error ? stderr : stdout, "%s", s);
}

static void print_integer(int32_t v, bool is_error) {
  fprintf(is_error ? stderr : stdout, "%d", v);
}

static void print_float(sifloat_t v, bool is_error) {
  fprintf(is_error ? stderr : stdout, "%f", v);
}

static void print_flush(bool is_error) {
  fprintf(is_error ? stderr : stdout, "\n");
}

EMSCRIPTEN_KEEPALIVE
void siwasm_alloc_heap(size_t size) {
  if (heap) {
    free(heap);
  }

  heap = malloc(size);
  if (!heap) {
    fprintf(stderr, "Warning: failed to allocate heap of size %ld; try again\n", size);
    pynter_setup_heap(0, 0);
    return;
  }
  pynter_setup_heap(heap, size);
}

EMSCRIPTEN_KEEPALIVE
void *siwasm_alloc(size_t size) {
  return malloc(size);
}

EMSCRIPTEN_KEEPALIVE
void siwasm_free(void *ptr) {
  free(ptr);
}

// Backs the pointer siwasm_run() returns: JS-side callers (see py-slang's
// pynter-wasm.ts) read the result directly out of WASM memory as a struct
// that is exactly pynter_value_t's layout on wasm32: with the default 64-bit
// NaN-boxing 16 bytes, {type: u32, padding: 4 bytes, value: 8 bytes} (a
// float is an f64 and an object the 64 bits of a NaN-box); with
// PYNTER_NANBOX32 8 bytes, {type: u32, value: 4 bytes}. Static (not stack-local) so the pointer stays valid
// after this function returns; zeroed on every call so a faulting run
// deterministically reports type 0 ("unknown"/no result) rather than
// leftover data from a previous run.
static pynter_value_t wasm_result;

// The layout JS-side callers rely on.
#ifdef PYNTER_NANBOX32
_Static_assert(sizeof(pynter_value_t) == 8 && offsetof(pynter_value_t, integer_value) == 4,
  "unexpected layout of pynter_value_t");
#else
_Static_assert(sizeof(pynter_value_t) == 16 && offsetof(pynter_value_t, integer_value) == 8,
  "unexpected layout of pynter_value_t");
#endif

static void set_printers(void) {
  pynter_printer_float = print_float;
  pynter_printer_integer = print_integer;
  pynter_printer_string = print_string;
  pynter_printer_flush = print_flush;
}

static pynter_value_t *report(pynter_fault_t fault) {
  if (fault) {
    printf("Program exited unsuccessfully: %s\n",
      fault >= (sizeof(fault_names)/sizeof(fault_names[0])) ? "(unknown fault)" : fault_names[fault]);
    memset(&wasm_result, 0, sizeof(wasm_result));
    return &wasm_result;
  }

  printf("Program exited with result type %s: ",
    wasm_result.type >= (sizeof(type_names)/sizeof(type_names[0])) ? "(unknown type)" : type_names[wasm_result.type]);

  switch (wasm_result.type) {
  case pynter_type_undefined:
    printf("undefined");
    break;
  case pynter_type_none:
    // Route through sidisplay_nanbox rather than hardcoding null/true/false
    // here: Pynter is Python-only and prints None/True/False (see display.h),
    // and these were the two call sites that bypassed that shared formatting.
    sidisplay_nanbox(NANBOX_OFNULL(), false);
    break;
  case pynter_type_boolean:
    sidisplay_nanbox(NANBOX_OFBOOL(wasm_result.boolean_value), false);
    break;
  case pynter_type_integer:
    printf("%d", wasm_result.integer_value);
    break;
  case pynter_type_float:
    printf("%f", wasm_result.float_value);
    break;
  case pynter_type_string:
    printf("%s", wasm_result.string_value);
    break;
  case pynter_type_array:
  case pynter_type_function:
  case pynter_type_complex:
    display_object_result(&wasm_result, false);
    break;
  default:
    printf("(unable to print value)");
    break;
  }

  printf("\n");

  return &wasm_result;
}

EMSCRIPTEN_KEEPALIVE
int32_t siwasm_fault_offset(unsigned int index) {
  return pynter_fault_offset(index);
}

EMSCRIPTEN_KEEPALIVE
pynter_value_t *siwasm_run(unsigned char *code, size_t code_size) {
  set_printers();
  memset(&wasm_result, 0, sizeof(wasm_result));
  return report(pynter_run(code, code_size, &wasm_result));
}

// See pynter_session_run in pynter.h for the arguments.
EMSCRIPTEN_KEEPALIVE
pynter_value_t *siwasm_session_run(unsigned char *code, size_t offset, size_t end) {
  set_printers();
  memset(&wasm_result, 0, sizeof(wasm_result));
  return report(pynter_session_run(code, offset, end, &wasm_result));
}
