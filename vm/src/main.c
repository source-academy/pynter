#include <pynter/config.h>

#include <pynter.h>

#include <pynter/heap.h>
#include <pynter/stack.h>
#include <pynter/program.h>
#include <pynter/vm.h>

/**
 * Validates the program header. Faults if it is invalid.
 */
static inline void validate_header(const pvm_header_t *const header) {
  if (header->magic != PVM_MAGIC) {
    SIDEBUG("Invalid magic: %x\n", header->magic);
    sifault(pynter_fault_invalid_program);
    return;
  }
}

/**
 * Expands our sinanbox_t result into a friendlier structure for external
 * consumers to use.
 */
static void set_result(sinanbox_t exec_result, pynter_value_t *result) {
  if (NANBOX_ISEMPTY(exec_result)) {
    SIDEBUG("Program did not return value from toplevel\n");
    return;
  }

  SIDEBUG("Return value: ");
  SIDEBUG_NANBOX(exec_result);
  SIDEBUG("\n");
  switch (NANBOX_GETTYPE(exec_result)) {
  NANBOX_CASES_TINT
    result->type = pynter_type_integer;
    result->integer_value = NANBOX_INT(exec_result);
    break;
  case NANBOX_TBOOL:
    result->type = pynter_type_boolean;
    result->boolean_value = NANBOX_BOOL(exec_result);
    break;
  case NANBOX_TUNDEF:
    result->type = pynter_type_undefined;
    break;
  case NANBOX_TNULL:
    result->type = pynter_type_none;
    break;
  case NANBOX_TIFN:
    result->type = pynter_type_function;
    result->object_value = NANBOX_BITS(exec_result);
    break;
  NANBOX_CASES_TPTR {
    siheap_header_t *obj = SIHEAP_NANBOXTOPTR(exec_result);
    switch (obj->type) {
    case sitype_strconst:
    case sitype_string:
    case sitype_strpair:
      result->type = pynter_type_string;
      result->string_value = sistrobj_tocharptr(obj);
      break;
    case sitype_intcont:
    case sitype_function:
      result->type = pynter_type_function;
      result->object_value = NANBOX_BITS(exec_result);
      break;
    case sitype_array:
      result->type = pynter_type_array;
      result->object_value = NANBOX_BITS(exec_result);
      break;
    case sitype_complex:
      result->type = pynter_type_complex;
      result->object_value = NANBOX_BITS(exec_result);
      break;
    case sitype_array_data:
    case sitype_empty:
    case sitype_frame:
    case sitype_free:
    case sitype_env:
    case sitype_iterator:
    default:
      SIBUGV("Unexpected return object type %d\n", obj->type);
      break;
    }
    break;
  }
  default:
    if (NANBOX_ISFLOAT(exec_result)) {
      result->type = pynter_type_float;
      result->float_value = NANBOX_FLOAT(exec_result);
    } else {
      SIBUGV("Unexpected NaNbox: " SINANBOX_BITS_FMT "\n", NANBOX_BITS(exec_result));
    }
    break;
  }
}

#define FAULT_OFFSETS 16

static uint32_t fault_offsets[FAULT_OFFSETS];
static unsigned int fault_offset_count = 0;

static void add_fault_offset(const opcode_t *address) {
  const uint32_t offset = address - sistate.program;
  for (unsigned int i = 0; i < fault_offset_count; ++i) {
    if (fault_offsets[i] == offset) {
      return;
    }
  }
  if (fault_offset_count < FAULT_OFFSETS) {
    fault_offsets[fault_offset_count++] = offset;
  }
}

// Reads the stack as the fault left it, so this must come before sistack_init.
static void record_fault_offsets(void) {
  // pynter_stop forgets the program, which offsets count from.
  if (!sistate.program) {
    return;
  }
  if (sistate.pc) {
    add_fault_offset(sistate.pc);
  }
  for (sinanbox_t *bottom = sistack_bottom; bottom > sistack;) {
    const siheap_frame_t *frame = (const siheap_frame_t *) SIHEAP_NANBOXTOPTR(*(bottom - 1));
    // NULL where a primitive, or the host, called into the program.
    if (frame->return_address) {
      // One byte back from the return address is inside the call.
      add_fault_offset(frame->return_address - 1);
    }
    bottom = frame->saved_stack_bottom;
  }
}

int32_t pynter_fault_offset(unsigned int index) {
  return index < fault_offset_count ? (int32_t) fault_offsets[index] : -1;
}

pynter_fault_t pynter_run(const unsigned char *const code, const size_t code_size, pynter_value_t *result) {
#ifndef PYNTER_STATIC_HEAP
  if (!siheap) {
    SIDEBUG("Heap not yet initialised!\n");
    return pynter_fault_uninitialised_heap;
  }
#endif

  sistate.fault_reason = pynter_fault_none;
  fault_offset_count = 0;
  sistate.program = code;
  sistate.program_end = code + code_size;
  sistate.running = true;
  sistate.pc = NULL;
  sistate.env = NULL;

  if (PYNTER_FAULTED()) {
    record_fault_offsets();
    *result = (pynter_value_t) { 0 };
    return sistate.fault_reason;
  }

  // Reset the heap and stack
  pynter_session_end();
  siheap_init();
  sistack_init();

  const pvm_header_t *header = (const pvm_header_t *) code;
  validate_header(header);

  const pvm_function_t *entry_fn = (const pvm_function_t *) SISTATE_ADDRTOPC(header->entry);
  sinanbox_t exec_result = siexec(entry_fn, NULL, 0, NULL);
  set_result(exec_result, result);

  return pynter_fault_none;
}

// The most that a function's environment can index.
#define SESSION_GLOBALS UINT8_MAX

static siheap_env_t *session_env = NULL;
// Held until the next run, as the caller may still be reading it.
static sinanbox_t session_result;

pynter_fault_t pynter_session_run(const unsigned char *const code, const size_t offset, const size_t end,
  pynter_value_t *result) {
#ifndef PYNTER_STATIC_HEAP
  if (!siheap) {
    SIDEBUG("Heap not yet initialised!\n");
    return pynter_fault_uninitialised_heap;
  }
#endif

  sistate.fault_reason = pynter_fault_none;
  fault_offset_count = 0;
  sistate.program = code;
  sistate.program_end = code + end;
  sistate.running = true;
  sistate.pc = NULL;
  sistate.env = NULL;

  if (PYNTER_FAULTED()) {
    record_fault_offsets();
    *result = (pynter_value_t) { 0 };
    sistack_init();
    sistate.env = NULL;
    // The last result's reference is dropped too, and its object may be freed.
    session_result = NANBOX_OFEMPTY();
    if (session_env) {
      siheap_recover(session_env);
    }
    return sistate.fault_reason;
  }

  sistack_init();
  if (!session_env) {
    siheap_init();
    session_env = sienv_new(NULL, SESSION_GLOBALS);
    siheap_intref(session_env);
    session_result = NANBOX_OFEMPTY();
  }
  siheap_intderefbox(session_result);
  siheap_derefbox(session_result);
  session_result = NANBOX_OFEMPTY();

  const pvm_header_t *header = (const pvm_header_t *) (code + offset);
  validate_header(header);

  const pvm_function_t *entry_fn = (const pvm_function_t *) SISTATE_ADDRTOPC(header->entry);
  session_result = siexec_in_env(entry_fn, session_env);
  siheap_intrefbox(session_result);
  set_result(session_result, result);

  return pynter_fault_none;
}

void pynter_session_end(void) {
  session_env = NULL;
}

void pynter_setup_heap(void *heap, size_t size) {
  pynter_session_end();
#ifdef PYNTER_STATIC_HEAP
(void) heap; (void) size;
return;
#else
  // The heap must be 8-aligned (see SIHEAP_ALIGN), and no larger than the
  // heap offset in a NaN-box can address.
  const size_t misalignment = ((uintptr_t) heap) % SIHEAP_ALIGN;
  const size_t adjust = misalignment ? SIHEAP_ALIGN - misalignment : 0;
  if (!heap || size < adjust) {
    siheap = NULL;
    siheap_size = 0;
    return;
  }
  size -= adjust;
#ifdef PYNTER_NANBOX32
  if (size > 0x400000u) {
    size = 0x400000u;
  }
#else
  if (size > UINT32_MAX) {
    size = UINT32_MAX;
  }
#endif
  siheap = ((unsigned char *) heap) + adjust;
  siheap_size = SIHEAP_ROUNDDOWN(size);
#endif
}

void pynter_stop(void) {
  sistop();
}
