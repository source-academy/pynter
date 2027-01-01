// Where pynter_fault_offset places a fault. The programs are built here to know the offset of each
// instruction.
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include <pynter.h>
#include <pynter/opcode.h>
#include <pynter/program.h>

#ifndef PYNTER_STATIC_HEAP
static unsigned char heap[0x8000];
#endif

// A session's programs share this buffer.
static unsigned char code[320];

// Lays out at `at` a program whose entry calls the function with body `callee`, at `at` + 40. The
// entry's call is at `at` + 25.
static size_t build(size_t at, const unsigned char *callee, size_t callee_size) {
  const pvm_header_t header = { PVM_MAGIC, 0, 0, (address_t) (at + 16), 0 };
  memcpy(code + at, &header, sizeof(header));

  const address_t callee_at = (address_t) (at + 40);
  unsigned char *to = code + at + 16;
  *to++ = 2; // stack size
  *to++ = 0; // environment size
  *to++ = 0; // arguments
  *to++ = 0; // no rest parameter
  *to++ = op_new_c;
  memcpy(to, &callee_at, sizeof(callee_at));
  to += sizeof(callee_at);
  *to++ = op_call;
  *to++ = 0;
  *to++ = op_ret_g;

  to = code + callee_at;
  *to++ = 2;
  *to++ = 0;
  *to++ = 0;
  *to++ = 0;
  memcpy(to, callee, callee_size);
  return (size_t) callee_at + 4 + callee_size;
}

static void stop(bool is_error) {
  (void) is_error;
  pynter_stop();
}

static void discard_string(const char *s, bool is_error) {
  (void) s;
  (void) is_error;
}

int main(void) {
#ifndef PYNTER_STATIC_HEAP
  pynter_setup_heap(heap, sizeof(heap));
#endif
  pynter_value_t result;

  // -None
  const unsigned char negate_none[] = { op_lgc_n, op_neg_g, op_ret_g };
  size_t end = build(0, negate_none, sizeof(negate_none));
  assert(pynter_session_run(code, 0, end, &result) == pynter_fault_type);
  assert(pynter_fault_offset(0) == 45);
  // Inside the entry's call, which is the two bytes from 25.
  assert(pynter_fault_offset(1) == 26);
  assert(pynter_fault_offset(2) == -1);

  // None()
  const unsigned char call_none[] = { op_lgc_n, op_call, 0, op_ret_g };
  end = build(32 * 6, call_none, sizeof(call_none));
  assert(pynter_session_run(code, 32 * 6, end, &result) == pynter_fault_type);

  // Stopped while display(None), primitive 5, is printing.
  const unsigned char display_none[] = { op_lgc_n, op_call_p, 5, 1, op_ret_g };
  end = build(32 * 7, display_none, sizeof(display_none));
  pynter_printer_string = discard_string;
  pynter_printer_flush = stop;
  assert(pynter_session_run(code, 32 * 7, end, &result) == pynter_fault_stopped);
  assert(pynter_fault_offset(0) == -1);

  // A run that does not fault leaves nothing.
  const unsigned char none[] = { op_lgc_n, op_ret_g };
  end = build(64, none, sizeof(none));
  assert(pynter_session_run(code, 64, end, &result) == pynter_fault_none);
  assert(pynter_fault_offset(0) == -1);

  // def f(): return 1 + f(), in effect: the recursion is listed once, and its caller is not lost.
  // The closure that it calls is the one at 128 + 40.
  unsigned char recurse[] = { op_new_c, 0, 0, 0, 0, op_call, 0, op_ret_g };
  const address_t self = 128 + 40;
  memcpy(recurse + 1, &self, sizeof(self));
  end = build(128, recurse, sizeof(recurse));
  assert(pynter_session_run(code, 128, end, &result) != pynter_fault_none);
  bool caller_listed = false;
  unsigned int count = 0;
  for (; pynter_fault_offset(count) >= 0; ++count) {
    caller_listed = caller_listed || pynter_fault_offset(count) == 128 + 26;
  }
  assert(caller_listed);
  assert(count <= 4);

  return 0;
}
