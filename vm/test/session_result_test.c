// A fault while the result of a chunk is being read: the session must not keep that result. The chunk
// is built here because py-slang compiles none that returns a value.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pynter.h>
#include <pynter/heap.h>
#include <pynter/opcode.h>
#include <pynter/program.h>

#ifndef PYNTER_STATIC_HEAP
static unsigned char heap[0x8000];
#endif

int main(void) {
#ifndef PYNTER_STATIC_HEAP
  pynter_setup_heap(heap, sizeof(heap));
#endif

  // Half the heap, so that the string that joins it to itself does not fit.
  const uint32_t length = PYNTER_HEAP_SIZE / 2;
  const size_t string_at = sizeof(pvm_header_t);
  const size_t function_at = (string_at + sizeof(pvm_constant_t) + length + 1 + 3) & ~(size_t) 3;

  unsigned char *const code = calloc(function_at + 64, 1);
  assert(code);

  const pvm_header_t header = { PVM_MAGIC, 0, 0, (address_t) function_at, 1 };
  memcpy(code, &header, sizeof(header));

  const pvm_constant_t string = { 1, length + 1 };
  memcpy(code + string_at, &string, sizeof(string));
  memset(code + string_at + sizeof(string), 'a', length);

  // return s + s
  const pvm_function_t function = { 2, 0, 0, 0, op_lgc_s };
  unsigned char *to = code + function_at;
  memcpy(to, &function, sizeof(function) - 1);
  to += sizeof(function) - 1;
  const address_t address = (address_t) string_at;
  for (int i = 0; i < 2; ++i) {
    *to++ = op_lgc_s;
    memcpy(to, &address, sizeof(address));
    to += sizeof(address);
  }
  *to++ = op_add_g;
  *to++ = op_ret_g;

  // The second run is the one that would release a result left over from the first.
  for (int i = 0; i < 2; ++i) {
    pynter_value_t result;
    const pynter_fault_t fault = pynter_session_run(code, 0, (size_t) (to - code), &result);
    printf("fault %d\n", fault);
    assert(fault == pynter_fault_out_of_memory);
  }

  free(code);
  return 0;
}
