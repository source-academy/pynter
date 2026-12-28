#include <pynter/config.h>

#include <math.h>
#include <inttypes.h>
#include <stdbool.h>
#include <string.h>

#include <pynter.h>

#include <pynter/opcode.h>
#include <pynter/fault.h>
#include <pynter/nanbox.h>
#include <pynter/heap.h>
#include <pynter/heap_obj.h>
#include <pynter/vm.h>
#include <pynter/stack.h>
#include <pynter/debug.h>
#include <pynter/program.h>

struct sistate sistate;

const sivmfnptr_t *sivmfn_vminternals = NULL;
size_t sivmfn_vminternal_count = 0;

pynter_printfn_string pynter_printer_string = NULL;
pynter_printfn_integer pynter_printer_integer = NULL;
pynter_printfn_float pynter_printer_float = NULL;
pynter_printfn_flush pynter_printer_flush = NULL;

#if 0
static inline void unimpl_instr() {
  SIBUGV("Unimplemented instruction %02x at address 0x%tx\n", *sistate.pc, SISTATE_CURADDR);
  sifault(pynter_fault_invalid_program);
}
#endif

/**
 * Coerces a boolean nanbox to the int (0 or 1) it represents for `==`/`!=`/
 * ordering purposes (Python's bool is an int subtype: `True == 1` is true).
 * Every other type passes through unchanged.
 *
 * Deliberately NOT used by `is`/`is not` (op_eq_p/op_neq_p below): identity
 * must keep bool and int distinct types (`1 is True` is false), unlike `==`.
 */
static inline sinanbox_t nanbox_int_if_bool(sinanbox_t v) {
  return NANBOX_ISBOOL(v) ? NANBOX_OFINT(NANBOX_BOOL(v)) : v;
}

// Nanbox-level convenience over siheap_is_complex (heap_obj.h) — shared with
// primitives.c, which checks the same predicate for is_complex()/real()/
// imag()/abs().
static inline bool sivm_is_complex(sinanbox_t v) {
  return NANBOX_ISPTR(v) && siheap_is_complex((siheap_header_t *) SIHEAP_NANBOXTOPTR(v));
}

/**
 * Promotes a plain numeric (int/float) or complex value into a (real, imag)
 * pair — used by every arithmetic/equality opcode's complex branch to treat
 * a mixed int/float/complex operand pair uniformly, matching Python's
 * numeric tower (int|float|complex) @ complex -> complex, per
 * docs/specs/python_typing.tex. Returns false (outputs untouched) for
 * anything else. `NANBOX_ISNUMERIC` alone doesn't cover `bool` (a distinct
 * nanbox tag) — that's fine here, since none of the plain-arithmetic
 * opcodes this feeds into (op_add_g etc.) coerce bool either; only
 * op_eq_g/op_neq_g's shared macro already applies `nanbox_int_if_bool` to
 * its operands before calling sivm_equal, so by the time this runs there a
 * bool has already become a plain int.
 */
static inline bool sivm_numeric_to_complex_parts(sinanbox_t v, sifloat_t *out_real, sifloat_t *out_imag) {
  if (NANBOX_ISNUMERIC(v)) {
    *out_real = NANBOX_TOFLOAT(v);
    *out_imag = 0.0;
    return true;
  }
  if (sivm_is_complex(v)) {
    siheap_complex_t *c = (siheap_complex_t *) SIHEAP_NANBOXTOPTR(v);
    *out_real = c->real;
    *out_imag = c->imag;
    return true;
  }
  return false;
}

static inline void sivm_push_complex_result(sifloat_t real, sifloat_t imag) {
  siheap_complex_t *result = sicomplex_new(real, imag);
  sistack_push(SIHEAP_PTRTONANBOX(result));
}

// A pair of arrays that is being compared, innermost first.
typedef struct sivm_equal_frame {
  const struct sivm_equal_frame *up;
  const siheap_array_t *left;
  const siheap_array_t *right;
} sivm_equal_frame_t;

static bool sivm_arrays_equal(siheap_array_t *la, siheap_array_t *ra, const sivm_equal_frame_t *up);

// Elements compare by identity first (PyObject_RichCompareBool's own optimization), so a NaN
// inside a list equals itself while a bare `x == x` on that NaN is False.
static bool sivm_element_equal(sinanbox_t l, sinanbox_t r, const sivm_equal_frame_t *up) {
  if (NANBOX_IDENTICAL(l, r)) {
    return true;
  }
  if (NANBOX_ISPTR(l) && NANBOX_ISPTR(r)) {
    siheap_header_t *hl = SIHEAP_NANBOXTOPTR(l);
    siheap_header_t *hr = SIHEAP_NANBOXTOPTR(r);
    if (hl->type == sitype_array && hr->type == sitype_array) {
      return sivm_arrays_equal((siheap_array_t *) hl, (siheap_array_t *) hr, up);
    }
  }
  return sivm_equal(l, r);
}

// Two arrays are equal when their elements are, element by element. The last element is
// followed in a loop rather than by a call, so a long chain of pairs (or a deep nest of
// one-element lists) does not use the C stack. A pair of arrays that is already being compared
// is assumed equal: either an enclosing call (found through `up`) or an earlier cell of this
// chain (found by Brent's cycle detection, which needs no memory), so lists that contain
// themselves terminate.
static bool sivm_arrays_equal(siheap_array_t *la, siheap_array_t *ra, const sivm_equal_frame_t *up) {
  siheap_array_t *mark_left = la;
  siheap_array_t *mark_right = ra;
  size_t window = 1;
  size_t steps = 0;

  for (;;) {
    if (la == ra) {
      return true;
    }
    if (la->count != ra->count) {
      return false;
    }
    for (const sivm_equal_frame_t *f = up; f != NULL; f = f->up) {
      if (f->left == la && f->right == ra) {
        return true;
      }
    }
    if (la->count == 0) {
      return true;
    }

    sivm_equal_frame_t frame = {up, la, ra};
    for (address_t i = 0; i + 1 < la->count; i++) {
      if (!sivm_element_equal(siarray_get(la, i), siarray_get(ra, i), &frame)) {
        return false;
      }
    }

    sinanbox_t last_left = siarray_get(la, la->count - 1);
    sinanbox_t last_right = siarray_get(ra, ra->count - 1);
    if (NANBOX_ISPTR(last_left) && NANBOX_ISPTR(last_right)) {
      siheap_header_t *hl = SIHEAP_NANBOXTOPTR(last_left);
      siheap_header_t *hr = SIHEAP_NANBOXTOPTR(last_right);
      if (hl->type == sitype_array && hr->type == sitype_array) {
        la = (siheap_array_t *) hl;
        ra = (siheap_array_t *) hr;
        if (la == mark_left && ra == mark_right) {
          return true;
        }
        if (++steps == window) {
          mark_left = la;
          mark_right = ra;
          window *= 2;
          steps = 0;
        }
        continue;
      }
    }
    return sivm_element_equal(last_left, last_right, &frame);
  }
}

bool sivm_equal(sinanbox_t l, sinanbox_t r) {
  l = nanbox_int_if_bool(l);
  r = nanbox_int_if_bool(r);

  if (NANBOX_IDENTICAL(l, r)) {
    // if they are *identical* then they are equal provided they are not NaN.
    // A complex value is a heap pointer, never bit-identical to
    // NANBOX_CANONICAL_NAN (that's a plain-float bit pattern) even when its
    // own real/imag component is NaN, so it needs its own check here rather
    // than falling through to the plain-float comparison below.
    if (sivm_is_complex(l)) {
      siheap_complex_t *c = (siheap_complex_t *) SIHEAP_NANBOXTOPTR(l);
      return !(isnan(c->real) || isnan(c->imag));
    }
    return !NANBOX_IDENTICAL(l, NANBOX_CANONICAL_NAN);
  } else if (sivm_is_complex(l) || sivm_is_complex(r)) {
    // Python's numeric tower: complex compares equal to a plain int/float
    // with the same real part and zero imaginary part (component-wise,
    // matching PyComplexNumber.equals() in py-slang's value-types.ts) —
    // covers complex==complex and complex==int/float either way round.
    sifloat_t lr, li, rr, ri;
    if (!sivm_numeric_to_complex_parts(l, &lr, &li) || !sivm_numeric_to_complex_parts(r, &rr, &ri)) {
      return false;
    }
    return lr == rr && li == ri;
  } else if (NANBOX_ISNUMERIC(l) && NANBOX_ISNUMERIC(r)) {
    switch (NANBOX_ISFLOAT(r) << 1 | NANBOX_ISFLOAT(l)) {
      case 0: /* neither are floats */
        return NANBOX_INT(l) == NANBOX_INT(r);
      case 1: /* v0 is float */
        return NANBOX_FLOAT(l) == NANBOX_INT(r);
      case 2: /* r is float */
        return NANBOX_INT(l) == NANBOX_FLOAT(r);
      case 3: /* both are float */
        return NANBOX_FLOAT(l) == NANBOX_FLOAT(r);
      default:
        SIBUG();
        sifault(pynter_fault_internal_error);
        return false;
    }
  } else if (NANBOX_ISPTR(l) & NANBOX_ISPTR(r)) {
    siheap_header_t *hv0 = SIHEAP_NANBOXTOPTR(l);
    siheap_header_t *hv1 = SIHEAP_NANBOXTOPTR(r);
    if (hv0 == hv1) {
      // Same object: equal outright, and (for arrays) avoids infinite
      // recursion on a self-referential array (mirrors CPython's `x is y`
      // identity-first shortcut in container comparison).
      return true;
    } else if (siheap_is_string(hv0) && siheap_is_string(hv1)) {
      return strcmp(sistrobj_tocharptr(hv0), sistrobj_tocharptr(hv1)) == 0;
    } else if (hv0->type == sitype_array && hv1->type == sitype_array) {
      return sivm_arrays_equal((siheap_array_t *) hv0, (siheap_array_t *) hv1, NULL);
    } else {
      // functions (and any other non-array, non-string heap object):
      // identical only if they are the SAME object.
      return false;
    }
  } else {
    // different types, so not equal
    return false;
  }
}

// Python list subscript (read via LDAG, write via STAG) semantics — see
// py-slang issue #299: index must be a genuine int (bool and float are both
// TypeErrors, even though a bool is numerically an int and a whole-valued
// float looks integral — matches docs/specs/python_typing_middle_34.tex and
// the TS reference's ListIndexTypeError), valid range is -len..len-1 with
// real negative wraparound (`i % len`, not auto-clamped), and out-of-range
// is always an IndexError — never silently returns undefined (read) or
// auto-grows the array (write, issue #294's original bug). This relies on
// `array->count` already being the list's true Python length at every call
// site: op_new_a now pre-sizes a list literal's array to its final element
// count up front (see that case below), so by the time any LDAG/STAG runs —
// whether finishing that same literal's construction or a later, genuinely
// separate subscript access — `count` is already correct and this check
// applies uniformly, with no separate "still under construction" case to
// special-case here.
static inline void pop_array_args(siheap_array_t **array, address_t *index) {
  sinanbox_t indexv = sistack_pop();
  sinanbox_t arrayv = sistack_pop();
  *array = SIHEAP_NANBOXTOPTR(arrayv);

  if (!NANBOX_ISPTR(arrayv) || (*array)->header.type != sitype_array) {
    sifault(pynter_fault_type);
    return;
  }

  if (!NANBOX_ISINT(indexv)) {
    sifault(pynter_fault_type);
    return;
  }

  int32_t idx = NANBOX_INT(indexv);
  int32_t len = (int32_t) (*array)->count;
  if (idx < 0) {
    idx += len;
  }
  if (idx < 0 || idx >= len) {
    sifault(pynter_fault_index_error);
    return;
  }

  *index = (address_t) idx;
}

/** Length in bytes of the UTF-8 sequence starting at a given lead byte. */
static inline size_t utf8_char_len(unsigned char lead) {
  if ((lead & 0x80) == 0x00) return 1;
  if ((lead & 0xE0) == 0xC0) return 2;
  if ((lead & 0xF0) == 0xE0) return 3;
  if ((lead & 0xF8) == 0xF0) return 4;
  return 1; // malformed lead byte -- advance by one to avoid an infinite loop
}

/**
 * Python str subscripting (`s[i]`) reads by Unicode code point, not UTF-8
 * byte -- pynter's own strings are stored as raw UTF-8 (see
 * sistrobj_tocharptr), so this walks lead bytes to find code point
 * boundaries rather than indexing the byte array directly (a family emoji
 * like a ZWJ sequence is several code points long; `s[1]` must land on the
 * second one, not the second byte). Two passes: first to get the code
 * point count (needed for negative-index wraparound and the range check,
 * mirroring pop_array_args' own array-length logic just above), then to
 * find the idx-th code point's own byte span. Faults the same way
 * pop_array_args does, for the same reasons (bad index type, out of
 * range) -- LDAG is the only caller (see its own case below); STAG never
 * reaches here, since Python strings are immutable and pop_array_args
 * (which STAG still uses unchanged) already rejects a non-array target.
 */
static inline sinanbox_t string_index(siheap_header_t *str_obj, sinanbox_t indexv) {
  if (!NANBOX_ISINT(indexv)) {
    sifault(pynter_fault_type);
    return NANBOX_OFEMPTY();
  }

  const char *s = sistrobj_tocharptr(str_obj);
  int32_t len = 0;
  for (const char *p = s; *p; p += utf8_char_len((unsigned char) *p)) {
    len++;
  }

  int32_t idx = NANBOX_INT(indexv);
  if (idx < 0) {
    idx += len;
  }
  if (idx < 0 || idx >= len) {
    sifault(pynter_fault_index_error);
    return NANBOX_OFEMPTY();
  }

  const char *p = s;
  for (int32_t i = 0; i < idx; ++i) {
    p += utf8_char_len((unsigned char) *p);
  }
  size_t char_len = utf8_char_len((unsigned char) *p);

  siheap_string_t *result = sistring_new((address_t) (char_len + 1));
  memcpy(result->string, p, char_len);
  result->string[char_len] = '\0';

  // A bare sitype_string is an internal-only flattening cache
  // (sistrpair_flatten's own output) -- siheap_is_string() faults on one
  // reaching the stack directly (see make_string_value() in primitives.c,
  // fixed for the same reason). Wrap it in a degenerate strpair (right =
  // NULL), taking over its existing refcount as `left` rather than via
  // sistrpair_new (which would add a second, unwanted ref).
  siheap_strpair_t *pair = (siheap_strpair_t *) siheap_malloc(sizeof(siheap_strpair_t), sitype_strpair);
  pair->left = &result->header;
  pair->right = NULL;
  return SIHEAP_PTRTONANBOX(pair);
}

static inline bool do_internal_function(
  const uint8_t id,
  const uint8_t num_args,
  size_t sizeof_instr,
  const bool is_primitive,
  const bool is_tailcall,
  const bool pop_fn) {
  if ((is_primitive && id >= SIVMFN_PRIMITIVE_COUNT) || (!is_primitive && id >= sivmfn_vminternal_count)) {
    SIDEBUG("Invalid %s function index %d\n", is_primitive ? "primitive" : "VM-internal", id);
    sifault(pynter_fault_invalid_program);
    return false;
  }

  // check that there are enough items on the stack
  if (num_args > 0) {
    sistack_peek(num_args - 1);
  }

  // call the function
  sinanbox_t retv = (is_primitive ? sivmfn_primitives : sivmfn_vminternals)[id](num_args, sistack_top - num_args);

  // pop the arguments off the stack
  for (unsigned int i = 0; i < num_args; ++i) {
    siheap_derefbox(sistack_pop());
  }

  // pop the function off the stack, if needed
  if (pop_fn) {
    siheap_derefbox(sistack_pop());
  }

  // if tail call, we destroy the caller's stack now, and "return" to the caller's caller
  if (is_tailcall) {
    siheap_deref(sistate.env);
    sistack_destroy(&sistate.pc, &sistate.env);
  } else {
    // otherwise we advance to the return address
    sistate.pc += sizeof_instr;
  }

  sistack_push(retv);

  // tail call from main
  if (is_tailcall && !sistate.pc) {
    return true;
  }

  return false;
}

#define DECLOPSTRUCT(type) const struct type *instr = (const struct type *) sistate.pc
#define ADVANCE_PCONE() sistate.pc += sizeof(opcode_t); continue
#define ADVANCE_PCI() sistate.pc += sizeof(*instr); continue

#ifdef PYNTER_SHORT_DOUBLE_WORKAROUND
/**
 * For systems (e.g. Arduino AVR) where double is actually an alias of float:
 * manually converts the bits of an IEEE 754 double into a float.
 */
static float sivm_float_of_f64_bits(uint64_t bits) {
  union {
    float value;
    uint32_t bits;
  } float_value;
  _Static_assert(sizeof(float_value) == 4, "union of float and uint32_t is not 32-bit");

  float_value.bits = 0;
  // sign bit
  if (bits & (((uint64_t)1) << 63)) {
    float_value.bits |= ((uint32_t)1) << 31;
  }

  const uint32_t offset_exponent = (bits >> 52) & 0x7FFu;
  const int32_t real_exponent = ((int32_t)offset_exponent) - 1023;
  const uint64_t f64_mantissa = bits & 0xFFFFFFFFFFFFFu;
  // lop off the bottom 29 bits..
  const uint32_t f32_mantissa = (bits >> 29) & 0x7FFFFFu;
  if (offset_exponent == 0x7FF) {
    // NaN or infinity
    // set all the exponent bits
    float_value.bits |= 0x7F800000u;
    if (f64_mantissa) {
      // NaN, just set this to canonical NaN
      float_value.bits = 0x7FC00000u;
    }
  } else if (offset_exponent == 0) {
    // f64 zero/subnormal: far below the f32 range, so a signed zero
  } else if (real_exponent >= -126 && real_exponent <= 127) {
    float_value.bits |= (real_exponent + 127) << 23;
    float_value.bits |= f32_mantissa;
  } else if (real_exponent < -126) {
    // underflow (flushes f32 subnormals to zero); keeps the sign bit
  } else {
    float_value.bits |= 0x7F800000u; // overflow: signed infinity
  }
  return float_value.value;
}
#endif

/**
 * Runs the main interpreter loop.
 */
static void main_loop(void) {
#ifdef PYNTER_DEBUG
  const opcode_t *previous_pc = NULL;
  (void) previous_pc;
#endif
  while (1) {
    if (!sistate.running) {
      SIDEBUG("The program has been stopped by the user.\n");
      sifault(pynter_fault_stopped);
      return;
    }

#ifdef PYNTER_DEBUG_MEMORY_CHECK
    debug_memorycheck();
#endif
#ifdef PYNTER_DEBUG
    if (sistate.pc >= sistate.program_end) {
      SIBUGV("Jumped out of bounds to 0x%tx after instruction at address 0x%tx\n", SISTATE_CURADDR, previous_pc - sistate.program);
      sifault(pynter_fault_internal_error);
      return;
    }
    previous_pc = sistate.pc;

    SITRACE("PC: 0x%tx; opcode: %02x (%s)\n", SISTATE_CURADDR, *sistate.pc, get_opcode_name(*sistate.pc));
#endif
    const opcode_t this_opcode = *sistate.pc;
    switch (this_opcode) {
    case op_nop:
      ADVANCE_PCONE();
    case op_ldc_i:
    case op_lgc_i: {
      DECLOPSTRUCT(op_i32);
      sistack_push(NANBOX_WRAP_INT(instr->operand));
      ADVANCE_PCI();
    }
    case op_ldc_f32:
    case op_lgc_f32: {
      DECLOPSTRUCT(op_f32);
      sistack_push(NANBOX_OFFLOAT(instr->operand));
      ADVANCE_PCI();
    }
    case op_ldc_f64:
    case op_lgc_f64: {
      DECLOPSTRUCT(op_f64);
#ifdef PYNTER_SHORT_DOUBLE_WORKAROUND
      sistack_push(NANBOX_OFFLOAT(sivm_float_of_f64_bits(instr->operand_u64)));
#else
      sistack_push(NANBOX_OFFLOAT((sifloat_t)instr->operand));
#endif
      ADVANCE_PCI();
    }
    case op_ldc_b_0:
    case op_lgc_b_0:
      sistack_push(NANBOX_OFBOOL(false));
      ADVANCE_PCONE();
    case op_ldc_b_1:
    case op_lgc_b_1:
      sistack_push(NANBOX_OFBOOL(true));
      ADVANCE_PCONE();
    case op_lgc_u:
      sistack_push(NANBOX_OFUNDEF());
      ADVANCE_PCONE();
    case op_lgc_n:
      sistack_push(NANBOX_OFNULL());
      ADVANCE_PCONE();
    case op_lgc_s: {
      DECLOPSTRUCT(op_address);
      const pvm_constant_t *string = (const pvm_constant_t *) (sistate.program + instr->address);
      siheap_strconst_t *obj = sistrconst_new(string);
      sistack_push(SIHEAP_PTRTONANBOX(obj));
      ADVANCE_PCI();
    }
    case op_lgc_c: {
      DECLOPSTRUCT(op_complex);
#ifdef PYNTER_SHORT_DOUBLE_WORKAROUND
      siheap_complex_t *obj = sicomplex_new(
        sivm_float_of_f64_bits(instr->real_u64), sivm_float_of_f64_bits(instr->imag_u64));
#else
      siheap_complex_t *obj = sicomplex_new((sifloat_t) instr->real, (sifloat_t) instr->imag);
#endif
      sistack_push(SIHEAP_PTRTONANBOX(obj));
      ADVANCE_PCI();
    }
    case op_pop_g:
    case op_pop_b:
    case op_pop_f:
      siheap_derefbox(sistack_pop());
      ADVANCE_PCONE();

#define ARITHMETIC_TYPECHECK() do { if (!NANBOX_ISNUMERIC(v0) || !NANBOX_ISNUMERIC(v1)) {\
  sifault(pynter_fault_type); \
  return; \
} } while (0)

    // TODO(#95): optimised _f variants
    case op_add_g:
    case op_add_f: {
      sinanbox_t v1 = sistack_pop();
      sinanbox_t v0 = sistack_pop();
      sinanbox_t r;

      if (NANBOX_ISNUMERIC(v0) && NANBOX_ISNUMERIC(v1)) {
        switch (NANBOX_ISFLOAT(v1) << 1 | NANBOX_ISFLOAT(v0)) {
        case 0: /* neither are floats */
          /* the sum of 2 small integers can overflow their type, use int64 instead */
          r = NANBOX_WRAP_INT(((int64_t) NANBOX_INT(v0)) + ((int64_t) NANBOX_INT(v1)));
          break;
        case 1: /* v0 is float */
          r = NANBOX_OFFLOAT(NANBOX_FLOAT(v0) + NANBOX_INT(v1));
          break;
        case 2: /* v1 is float */
          r = NANBOX_OFFLOAT(NANBOX_INT(v0) + NANBOX_FLOAT(v1));
          break;
        case 3: /* both are float */
          r = NANBOX_OFFLOAT(NANBOX_FLOAT(v0) + NANBOX_FLOAT(v1));
          break;
        default:
          SIBUG();
          sifault(pynter_fault_internal_error);
          break;
        }
      } else if (sivm_is_complex(v0) || sivm_is_complex(v1)) {
        sifloat_t r0, i0, r1, i1;
        if (!sivm_numeric_to_complex_parts(v0, &r0, &i0) || !sivm_numeric_to_complex_parts(v1, &r1, &i1)) {
          SIDEBUG("Invalid operands to add.\n");
          sifault(pynter_fault_type);
          return;
        }
        siheap_complex_t *result = sicomplex_new(r0 + r1, i0 + i1);
        r = SIHEAP_PTRTONANBOX(result);
      } else if (NANBOX_ISPTR(v0) & NANBOX_ISPTR(v1)) {
        siheap_header_t *hv0 = SIHEAP_NANBOXTOPTR(v0);
        siheap_header_t *hv1 = SIHEAP_NANBOXTOPTR(v1);

        if (siheap_is_string(hv0) && siheap_is_string(hv1)) {
          // if either are empty string, no-op
          if (hv0->type == sitype_strconst && *(((siheap_strconst_t *) hv0)->string->data) == '\0') {
            siheap_ref(hv1);
            r = v1;
          } else if (hv1->type == sitype_strconst && *(((siheap_strconst_t *) hv1)->string->data) == '\0') {
            siheap_ref(hv0);
            r = v0;
          } else {
            siheap_strpair_t *obj = sistrpair_new(hv0, hv1);
            r = SIHEAP_PTRTONANBOX(obj);
          }
        } else {
          SIDEBUG("Invalid operands to add.\n");
          sifault(pynter_fault_type);
          return;
        }
      } else {
        SIDEBUG("Invalid operands to add.\n");
        sifault(pynter_fault_type);
        return;
      }

      sistack_push(r);
      siheap_derefbox(v0);
      siheap_derefbox(v1);
      ADVANCE_PCONE();
    }
    break;
    case op_sub_g:
    case op_sub_f: {
      sinanbox_t v1 = sistack_pop();
      sinanbox_t v0 = sistack_pop();

      // Checked before ARITHMETIC_TYPECHECK(), which faults on any
      // non-NANBOX_ISNUMERIC operand — a complex operand is a heap pointer,
      // not numeric, so would otherwise incorrectly fault type error before
      // this branch gets a chance to run (same pattern as op_mul_g's list-
      // repetition special case above).
      if (sivm_is_complex(v0) || sivm_is_complex(v1)) {
        sifloat_t r0, i0, r1, i1;
        if (!sivm_numeric_to_complex_parts(v0, &r0, &i0) || !sivm_numeric_to_complex_parts(v1, &r1, &i1)) {
          sifault(pynter_fault_type);
          return;
        }
        sivm_push_complex_result(r0 - r1, i0 - i1);
        siheap_derefbox(v0);
        siheap_derefbox(v1);
        ADVANCE_PCONE();
      }

      ARITHMETIC_TYPECHECK();
      sinanbox_t r;
      switch (NANBOX_ISFLOAT(v1) << 1 | NANBOX_ISFLOAT(v0)) {
      case 0: /* neither are floats */
        /* the difference of 2 small integers can overflow their type, use int64 instead */
        r = NANBOX_WRAP_INT(((int64_t) NANBOX_INT(v0)) - ((int64_t) NANBOX_INT(v1)));
        break;
      case 1: /* v0 is float */
        r = NANBOX_OFFLOAT(NANBOX_FLOAT(v0) - NANBOX_INT(v1));
        break;
      case 2: /* v1 is float */
        r = NANBOX_OFFLOAT(NANBOX_INT(v0) - NANBOX_FLOAT(v1));
        break;
      case 3: /* both are float */
        r = NANBOX_OFFLOAT(NANBOX_FLOAT(v0) - NANBOX_FLOAT(v1));
        break;
      default:
        SIBUG();
        sifault(pynter_fault_internal_error);
        return;
      }
      sistack_push(r);
      /* No need to deref v0 and v1; they are either numbers (which are not on the heap) */
      /* or they are not (in which case we would have faulted) */
      ADVANCE_PCONE();
    }

    case op_mul_g:
    case op_mul_f: {
      sinanbox_t v1 = sistack_pop();
      sinanbox_t v0 = sistack_pop();

      // Python list repetition (list * int / int * list) — see py-slang
      // issue #299. Checked before ARITHMETIC_TYPECHECK() since an array
      // operand isn't NANBOX_ISNUMERIC and would otherwise incorrectly fault
      // as a type error before this special case gets a chance to run.
      bool v0_is_array = NANBOX_ISPTR(v0) && ((siheap_array_t *) SIHEAP_NANBOXTOPTR(v0))->header.type == sitype_array;
      bool v1_is_array = NANBOX_ISPTR(v1) && ((siheap_array_t *) SIHEAP_NANBOXTOPTR(v1))->header.type == sitype_array;
      if (v0_is_array || v1_is_array) {
        // list * list is never valid, and the non-list operand must be a
        // genuine int — bool and float are both TypeErrors (matches
        // docs/specs/python_typing_middle_34.tex's ListMultiplyTypeError),
        // even though a bool is numerically an int and a whole-valued float
        // looks integral.
        if (v0_is_array == v1_is_array || !NANBOX_ISINT(v0_is_array ? v1 : v0)) {
          sifault(pynter_fault_type);
          return;
        }

        siheap_array_t *src = (siheap_array_t *) SIHEAP_NANBOXTOPTR(v0_is_array ? v0 : v1);
        int32_t n = NANBOX_INT(v0_is_array ? v1 : v0);
        address_t srclen = src->count;
        // n and srclen are each individually bounded (by NANBOX_INTMAX and
        // the heap size), but their product isn't -- computed in uint64_t first so an
        // unreasonably large repeat count/list can't silently wrap the
        // 32-bit address_t result into a too-small allocation.
        uint64_t newlen64 = n > 0 ? (uint64_t) n * srclen : 0;
        if (newlen64 > UINT32_MAX) {
          sifault(pynter_fault_out_of_memory);
          return;
        }
        address_t newlen = (address_t) newlen64;

        siheap_array_t *result = siarray_new(newlen);
        result->count = newlen;
        for (address_t i = 0; i < newlen; ++i) {
          sinanbox_t elem = siarray_get(src, i % srclen);
          siheap_refbox(elem);
          result->data->data[i] = elem;
        }

        siheap_derefbox(v0_is_array ? v0 : v1);
        sistack_push(SIHEAP_PTRTONANBOX(result));
        ADVANCE_PCONE();
      }

      // Complex multiplication — same "check before ARITHMETIC_TYPECHECK()"
      // reasoning as the array case above.
      if (sivm_is_complex(v0) || sivm_is_complex(v1)) {
        sifloat_t r0, i0, r1, i1;
        if (!sivm_numeric_to_complex_parts(v0, &r0, &i0) || !sivm_numeric_to_complex_parts(v1, &r1, &i1)) {
          sifault(pynter_fault_type);
          return;
        }
        // (a+bi)*(c+di) = (ac - bd) + (bc + ad)i
        sivm_push_complex_result(r0 * r1 - i0 * i1, i0 * r1 + r0 * i1);
        siheap_derefbox(v0);
        siheap_derefbox(v1);
        ADVANCE_PCONE();
      }

      ARITHMETIC_TYPECHECK();
      sinanbox_t r;
      switch (NANBOX_ISFLOAT(v1) << 1 | NANBOX_ISFLOAT(v0)) {
      case 0: /* neither are floats */
        /* this can overflow, use int64 instead */
        r = NANBOX_WRAP_INT(((int64_t) NANBOX_INT(v0)) * ((int64_t) NANBOX_INT(v1)));
        break;
      case 1: /* v0 is float */
        r = NANBOX_OFFLOAT(NANBOX_FLOAT(v0) *  NANBOX_INT(v1));
        break;
      case 2: /* v1 is float */
        r = NANBOX_OFFLOAT(NANBOX_INT(v0) * NANBOX_FLOAT(v1));
        break;
      case 3: /* both are float */
        r = NANBOX_OFFLOAT(NANBOX_FLOAT(v0) * NANBOX_FLOAT(v1));
        break;
      default:
        SIBUG();
        sifault(pynter_fault_internal_error);
        return;
      }
      sistack_push(r);
      /* No need to deref v0 and v1; they are either numbers (which are not on the heap) */
      /* or they are not (in which case we would have faulted) */
      ADVANCE_PCONE();
    }

    case op_div_g:
    case op_div_f: {
      sinanbox_t v1 = sistack_pop();
      sinanbox_t v0 = sistack_pop();

      if (sivm_is_complex(v0) || sivm_is_complex(v1)) {
        sifloat_t a, b, c, d;
        if (!sivm_numeric_to_complex_parts(v0, &a, &b) || !sivm_numeric_to_complex_parts(v1, &c, &d)) {
          sifault(pynter_fault_type);
          return;
        }
        if (c == 0 && d == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        // Smith's algorithm (scale by the larger-magnitude component first)
        // to avoid premature overflow/underflow — matches
        // PyComplexNumber.divBy() in py-slang's value-types.ts exactly,
        // itself a port of CPython's own complexobject.c division.
        sifloat_t absC = SIFL(fabs)(c);
        sifloat_t absD = SIFL(fabs)(d);
        sifloat_t real, imag;
        if (absD < absC) {
          sifloat_t ratio = d / c;
          sifloat_t denom = c + d * ratio;
          real = (a + b * ratio) / denom;
          imag = (b - a * ratio) / denom;
        } else {
          sifloat_t ratio = c / d;
          sifloat_t denom = d + c * ratio;
          real = (a * ratio + b) / denom;
          imag = (b * ratio - a) / denom;
        }
        sivm_push_complex_result(real, imag);
        siheap_derefbox(v0);
        siheap_derefbox(v1);
        ADVANCE_PCONE();
      }

      ARITHMETIC_TYPECHECK();
      sinanbox_t r;
      switch (NANBOX_ISFLOAT(v1) << 1 | NANBOX_ISFLOAT(v0)) {
      case 0: /* neither are floats */
        if (NANBOX_INT(v1) == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        r = NANBOX_OFFLOAT(((sifloat_t) NANBOX_INT(v0)) / NANBOX_INT(v1));
        break;
      case 1: /* v0 is float */
        if (NANBOX_INT(v1) == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        r = NANBOX_OFFLOAT(NANBOX_FLOAT(v0) / NANBOX_INT(v1));
        break;
      case 2: /* v1 is float */
        if (NANBOX_FLOAT(v1) == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        r = NANBOX_OFFLOAT(NANBOX_INT(v0) / NANBOX_FLOAT(v1));
        break;
      case 3: /* both are float */
        if (NANBOX_FLOAT(v1) == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        r = NANBOX_OFFLOAT(NANBOX_FLOAT(v0) / NANBOX_FLOAT(v1));
        break;
      default:
        SIBUG();
        sifault(pynter_fault_internal_error);
        return;
      }
      sistack_push(r);
      /* No need to deref v0 and v1; they are either numbers (which are not on the heap) */
      /* or they are not (in which case we would have faulted) */
      ADVANCE_PCONE();
    }

    // Python `%` is floored modulo (result takes the divisor's sign, e.g.
    // -7 % 3 == 2) unlike C's fmod/fmodf (which takes the dividend's sign,
    // e.g. fmodf(-7, 3) == -1) — see py-slang's own reference semantics,
    // engines/cse/utils.ts's pythonMod. It also preserves int-ness when both
    // operands are ints (2 % 2 is the int 0, not the float 0.0), matching
    // op_add_g/op_sub_g/op_mul_g's case-0 int branch just above, not
    // op_div_g's "always float" true-division behavior.
    //
    // The int/int branch below needs an explicit zero-divisor check that the
    // float branches don't: C's `%` on ints is undefined behaviour (a SIGFPE
    // crash on most platforms) for a zero divisor, unlike fmodf(x, 0.0),
    // which is well-defined (NaN) — the previous version of this opcode
    // never crashed here only because it (incorrectly) ran every case
    // through fmodf, floats included; preserving int-ness in the fix means
    // this case now takes the real `%` operator, so it needs the guard
    // fmodf was accidentally providing for free before.
    case op_mod_g:
    case op_mod_f: {
      sinanbox_t v1 = sistack_pop();
      sinanbox_t v0 = sistack_pop();
      ARITHMETIC_TYPECHECK();
      sinanbox_t r;
      switch (NANBOX_ISFLOAT(v1) << 1 | NANBOX_ISFLOAT(v0)) {
      case 0: { /* neither are floats */
        // int64_t, so that INT32_MIN % -1 doesn't overflow (and trap)
        int64_t divisor = NANBOX_INT(v1);
        if (divisor == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        int64_t m = ((int64_t) NANBOX_INT(v0)) % divisor;
        if (m != 0 && (m < 0) != (divisor < 0)) {
          m += divisor;
        }
        r = NANBOX_WRAP_INT(m);
        break;
      }
      case 1: { /* v0 is float */
        sifloat_t divisor = (sifloat_t) NANBOX_INT(v1);
        if (divisor == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        sifloat_t m = SIFL(fmod)(NANBOX_FLOAT(v0), divisor);
        if (m != 0 && (m < 0) != (divisor < 0)) {
          m += divisor;
        }
        r = NANBOX_OFFLOAT(m);
        break;
      }
      case 2: { /* v1 is float */
        sifloat_t divisor = NANBOX_FLOAT(v1);
        if (divisor == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        sifloat_t m = SIFL(fmod)(NANBOX_INT(v0), divisor);
        if (m != 0 && (m < 0) != (divisor < 0)) {
          m += divisor;
        }
        r = NANBOX_OFFLOAT(m);
        break;
      }
      case 3: { /* both are float */
        sifloat_t divisor = NANBOX_FLOAT(v1);
        if (divisor == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        sifloat_t m = SIFL(fmod)(NANBOX_FLOAT(v0), divisor);
        if (m != 0 && (m < 0) != (divisor < 0)) {
          m += divisor;
        }
        r = NANBOX_OFFLOAT(m);
        break;
      }
      default:
        SIBUG();
        sifault(pynter_fault_internal_error);
        break;
      }
      sistack_push(r);
      /* No need to deref v0 and v1; they are either numbers (which are not on the heap) */
      /* or they are not (in which case we would have faulted) */
      ADVANCE_PCONE();
    }

    // Python `//` floors toward negative infinity (result takes the
    // divisor's sign, e.g. -7 // 3 == -3), unlike C's `/` on ints (truncates
    // toward zero, e.g. -7 / 3 == -2 in C) — same floored-division family as
    // `%` just above (indeed floor(a/b)*b + (a mod b) == a always holds).
    // Stays int-typed when both operands are ints, matching op_mod_g's
    // case-0 branch, not op_div_g's "always float" true division. Raises
    // Python's actual ZeroDivisionError (pynter_fault_divide_by_zero) on a
    // zero divisor, in every int/float combination, matching op_div_g/
    // op_mod_g just above (pynter#31 — op_div_g's own check was missing
    // this until then, silently producing IEEE `inf`/`nan` instead).
    case op_floordiv_g:
    case op_floordiv_f: {
      sinanbox_t v1 = sistack_pop();
      sinanbox_t v0 = sistack_pop();
      ARITHMETIC_TYPECHECK();
      sinanbox_t r;
      switch (NANBOX_ISFLOAT(v1) << 1 | NANBOX_ISFLOAT(v0)) {
      case 0: { /* neither are floats */
        // int64_t, so that INT32_MIN // -1 (2**31) doesn't overflow (and trap)
        int64_t divisor = NANBOX_INT(v1);
        if (divisor == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        int64_t dividend = NANBOX_INT(v0);
        int64_t q = dividend / divisor;
        int64_t rem = dividend % divisor;
        if (rem != 0 && (rem < 0) != (divisor < 0)) {
          q -= 1;
        }
        r = NANBOX_WRAP_INT(q);
        break;
      }
      case 1: { /* v0 is float */
        sifloat_t divisor = (sifloat_t) NANBOX_INT(v1);
        if (divisor == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        r = NANBOX_OFFLOAT(SIFL(floor)(NANBOX_FLOAT(v0) / divisor));
        break;
      }
      case 2: { /* v1 is float */
        sifloat_t divisor = NANBOX_FLOAT(v1);
        if (divisor == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        r = NANBOX_OFFLOAT(SIFL(floor)(NANBOX_INT(v0) / divisor));
        break;
      }
      case 3: { /* both are float */
        sifloat_t divisor = NANBOX_FLOAT(v1);
        if (divisor == 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        r = NANBOX_OFFLOAT(SIFL(floor)(NANBOX_FLOAT(v0) / divisor));
        break;
      }
      default:
        SIBUG();
        sifault(pynter_fault_internal_error);
        break;
      }
      sistack_push(r);
      /* No need to deref v0 and v1; they are either numbers (which are not on the heap) */
      /* or they are not (in which case we would have faulted) */
      ADVANCE_PCONE();
    }

    // `**`, matching py-slang's own reference semantics (PVMLInterpreter's
    // powArith): int**int stays int for a non-negative exponent, a negative
    // exponent (or any float operand) always promotes to float. Python's
    // ints are arbitrary-precision, but this VM's aren't — like op_mul_g
    // above, an int result outside the small-int range gracefully degrades to
    // float, computed via double (not a manual integer power loop) since
    // anything in range is comfortably exact in a double's 52-bit mantissa
    // (the range of a small int is at most 32 bits).
    // `0 ** negative` is Python's ZeroDivisionError, checked explicitly
    // since C's pow/powf would otherwise happily return +inf.
    case op_pow_g: {
      sinanbox_t v1 = sistack_pop();
      sinanbox_t v0 = sistack_pop();

      if (sivm_is_complex(v0) || sivm_is_complex(v1)) {
        sifloat_t a, b, A, B;
        if (!sivm_numeric_to_complex_parts(v0, &a, &b) || !sivm_numeric_to_complex_parts(v1, &A, &B)) {
          sifault(pynter_fault_type);
          return;
        }
        // Polar form: z**w = exp(w * log(z)) — matches PyComplexNumber.pow()
        // in py-slang's value-types.ts exactly. z == 0 with a negative-real
        // or non-real exponent is a ZeroDivisionError in real Python (e.g.
        // `0**(-1)`, `0**1j`), same as plain 0**negative below.
        sifloat_t mag = SIFL(hypot)(a, b);
        sifloat_t theta = SIFL(atan2)(b, a);
        sifloat_t real, imag;
        if (mag == 0.0) {
          if (A < 0.0 || B != 0.0) {
            sifault(pynter_fault_divide_by_zero);
            return;
          }
          real = 0.0;
          imag = 0.0;
        } else {
          sifloat_t logMag = SIFL(log)(mag);
          sifloat_t realExpPart = A * logMag - B * theta;
          sifloat_t imagExpPart = B * logMag + A * theta;
          sifloat_t expOfReal = SIFL(exp)(realExpPart);
          real = expOfReal * SIFL(cos)(imagExpPart);
          imag = expOfReal * SIFL(sin)(imagExpPart);
        }
        sivm_push_complex_result(real, imag);
        siheap_derefbox(v0);
        siheap_derefbox(v1);
        ADVANCE_PCONE();
      }

      ARITHMETIC_TYPECHECK();
      sinanbox_t r;
      switch (NANBOX_ISFLOAT(v1) << 1 | NANBOX_ISFLOAT(v0)) {
      case 0: { /* neither are floats: base ** exponent, both int */
        int32_t base = NANBOX_INT(v0);
        int32_t exponent = NANBOX_INT(v1);
        if (exponent < 0) {
          if (base == 0) {
            sifault(pynter_fault_divide_by_zero);
            return;
          }
          r = NANBOX_OFFLOAT(SIFL(pow)((sifloat_t) base, (sifloat_t) exponent));
        } else {
          // Bounds-check the double result *before* any llround/int64
          // conversion, not after (unlike NANBOX_WRAP_INT's usual
          // int64-then-compare pattern, used elsewhere for op_mul_g): a huge
          // exponent can send pow() to +inf or any magnitude vastly beyond
          // what long long can hold, and llround() on an out-of-range double
          // is undefined behaviour per the C standard — checking the range
          // on the double itself is always well-defined, so it must come
          // first.
          double result = pow((double) base, (double) exponent);
          if (result >= NANBOX_INTMIN && result <= NANBOX_INTMAX) {
            r = NANBOX_OFINT((int32_t) llround(result));
          } else {
            r = NANBOX_OFFLOAT((sifloat_t) result);
          }
        }
        break;
      }
      case 1: { /* v0 (base) is float */
        if (NANBOX_FLOAT(v0) == 0 && NANBOX_INT(v1) < 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        r = NANBOX_OFFLOAT(SIFL(pow)(NANBOX_FLOAT(v0), (sifloat_t) NANBOX_INT(v1)));
        break;
      }
      case 2: { /* v1 (exponent) is float */
        if (NANBOX_INT(v0) == 0 && NANBOX_FLOAT(v1) < 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        r = NANBOX_OFFLOAT(SIFL(pow)((sifloat_t) NANBOX_INT(v0), NANBOX_FLOAT(v1)));
        break;
      }
      case 3: { /* both float */
        if (NANBOX_FLOAT(v0) == 0 && NANBOX_FLOAT(v1) < 0) {
          sifault(pynter_fault_divide_by_zero);
          return;
        }
        r = NANBOX_OFFLOAT(SIFL(pow)(NANBOX_FLOAT(v0), NANBOX_FLOAT(v1)));
        break;
      }
      default:
        SIBUG();
        sifault(pynter_fault_internal_error);
        break;
      }
      sistack_push(r);
      /* No need to deref v0 and v1; they are either numbers (which are not on the heap) */
      /* or they are not (in which case we would have faulted) */
      ADVANCE_PCONE();
    }

    case op_neg_g:
    case op_neg_f: {
      sinanbox_t v1 = sistack_pop();

      if (NANBOX_ISINT(v1)) {
        sistack_push(NANBOX_WRAP_INT(-((int64_t) NANBOX_INT(v1))));
      } else if (NANBOX_ISFLOAT(v1)) {
        sistack_push(NANBOX_OFFLOAT(-NANBOX_FLOAT(v1)));
      } else if (sivm_is_complex(v1)) {
        siheap_complex_t *c = (siheap_complex_t *) SIHEAP_NANBOXTOPTR(v1);
        sivm_push_complex_result(-c->real, -c->imag);
        siheap_derefbox(v1);
      } else {
        sifault(pynter_fault_type);
        return;
      }

      ADVANCE_PCONE();
    }

    case op_not_g:
    case op_not_b: {
      sinanbox_t v = sistack_pop();
      if (!NANBOX_ISBOOL(v)) {
        sifault(pynter_fault_type);
        return;
      }
      sistack_push(NANBOX_OFBOOL(!NANBOX_BOOL(v)));
      ADVANCE_PCONE();
    }

#define COMPARISON_OP(op) { \
      /* Booleans order as the ints they are (True < 2 is true), as in CPython. */ \
      sinanbox_t v1 = nanbox_int_if_bool(sistack_pop()); \
      sinanbox_t v0 = nanbox_int_if_bool(sistack_pop()); \
      sinanbox_t r; \
 \
      if (NANBOX_ISNUMERIC(v0) && NANBOX_ISNUMERIC(v1)) { \
        switch (NANBOX_ISFLOAT(v1) << 1 | NANBOX_ISFLOAT(v0)) { \
        case 0: /* neither are floats */ \
          r = NANBOX_OFBOOL(NANBOX_INT(v0) op NANBOX_INT(v1)); \
          break; \
        case 1: /* v0 is float */ \
          r = NANBOX_OFBOOL(NANBOX_FLOAT(v0) op NANBOX_INT(v1)); \
          break; \
        case 2: /* v1 is float */ \
          r = NANBOX_OFBOOL(NANBOX_INT(v0) op NANBOX_FLOAT(v1)); \
          break; \
        case 3: /* both are float */ \
          r = NANBOX_OFBOOL(NANBOX_FLOAT(v0) op NANBOX_FLOAT(v1)); \
          break; \
        default: \
          SIBUG(); \
          sifault(pynter_fault_internal_error); \
          break; \
        } \
      } else if (NANBOX_ISPTR(v0) & NANBOX_ISPTR(v1)) { \
        siheap_header_t *hv0 = SIHEAP_NANBOXTOPTR(v0); \
        siheap_header_t *hv1 = SIHEAP_NANBOXTOPTR(v1); \
        if (siheap_is_string(hv0) && siheap_is_string(hv1)) { \
          r = NANBOX_OFBOOL(strcmp(sistrobj_tocharptr(hv0), sistrobj_tocharptr(hv1)) op 0); \
        } else { \
          SIDEBUG("Invalid operands to comparison.\n"); \
          sifault(pynter_fault_type); \
          return; \
        } \
      } else { \
        SIDEBUG("Invalid operands to comparison.\n"); \
        sifault(pynter_fault_type); \
        return; \
      } \
 \
      sistack_push(r); \
      siheap_derefbox(v0); \
      siheap_derefbox(v1); \
      ADVANCE_PCONE(); \
    }

    case op_lt_g:
    case op_lt_f:
      COMPARISON_OP(<)
    case op_gt_g:
    case op_gt_f:
      COMPARISON_OP(>)
    case op_le_g:
    case op_le_f:
      COMPARISON_OP(<=)
    case op_ge_g:
    case op_ge_f:
      COMPARISON_OP(>=)
    case op_neq_g:
    case op_neq_f:
    case op_neq_b:
    case op_eq_g:
    case op_eq_f:
    case op_eq_b: {
      sinanbox_t v0 = sistack_pop();
      sinanbox_t v1 = sistack_pop();
      bool r = sivm_equal(v1, v0);

      if (this_opcode >= op_neq_g) {
        r = !r;
      }

      sistack_push(NANBOX_OFBOOL(r));
      siheap_derefbox(v0);
      siheap_derefbox(v1);
      ADVANCE_PCONE();
    }

    // Python `is`/`is not`: identity, not `eq_g`/`neq_g`'s structural equality
    // (see sivm_equal above) — deliberately does not coerce bool to int (so
    // `1 is True` is false) and, for heap pointers, never treats two distinct
    // objects as identical (so `[1, 2] is [1, 2]` is false even though
    // `[1, 2] == [1, 2]` is true). A py-slang PVML extension: no equivalent
    // in Sinter/SVML, since Source has no `is` operator.
    case op_eq_p:
    case op_neq_p: {
      sinanbox_t v0 = sistack_pop();
      sinanbox_t v1 = sistack_pop();
      bool r;
      if (sivm_is_complex(v0) && sivm_is_complex(v1) && !NANBOX_IDENTICAL(v0, v1)) {
        // `is`/`is not` between two *distinct* complex objects compares by
        // value, not object identity — matches CSE's own pyIdentical()
        // (operators.ts), where PyComplexNumber is "a boxed-but-value-
        // semantic type in this dialect": two independently-constructed
        // complex literals with the same real/imag are `is`-identical even
        // though they're different heap objects, unlike every other heap-
        // allocated type here. Only applies complex-to-complex — a plain
        // int/float is never `is` a complex regardless of numeric value
        // (unlike `==`, which does cross-type-compare them — see
        // sivm_equal above). The *same* object (checked first, via
        // NANBOX_IDENTICAL, falling to the plain branch below) must stay
        // `is`-identical to itself even when it holds NaN — CSE's own
        // pyIdentical() has an unconditional `left === right` reference
        // fast path ahead of its own complex-specific value-equals() branch
        // for exactly this reason, and real == comparisons on NaN
        // components must not apply once two operands are already known to
        // be the same object.
        siheap_complex_t *c0 = (siheap_complex_t *) SIHEAP_NANBOXTOPTR(v0);
        siheap_complex_t *c1 = (siheap_complex_t *) SIHEAP_NANBOXTOPTR(v1);
        r = c0->real == c1->real && c0->imag == c1->imag;
      } else {
        r = NANBOX_IDENTICAL(v0, v1);
      }

      if (this_opcode == op_neq_p) {
        r = !r;
      }

      sistack_push(NANBOX_OFBOOL(r));
      siheap_derefbox(v0);
      siheap_derefbox(v1);
      ADVANCE_PCONE();
    }

    case op_new_c: {
      DECLOPSTRUCT(op_address);
      const pvm_function_t *fn_code = (const pvm_function_t *) SISTATE_ADDRTOPC(instr->address);
      siheap_function_t *fn_obj = sifunction_new(fn_code, sistate.env);
      sistack_push(SIHEAP_PTRTONANBOX(fn_obj));
      ADVANCE_PCI();
    }

    case op_new_c_p: {
      DECLOPSTRUCT(op_oneindex);
      sistack_push(NANBOX_OFIFN_PRIMITIVE(instr->index));
      ADVANCE_PCI();
    }

    case op_new_c_v: {
      DECLOPSTRUCT(op_oneindex);
      sistack_push(NANBOX_OFIFN_VM(instr->index));
      ADVANCE_PCI();
    }

    case op_new_a: {
      // Operand is the array's final Python length (e.g. a list literal's
      // element count) — pre-sizing here, rather than growing from empty as
      // elements are stored, means every subsequent STAG (whether finishing
      // this literal's own construction or a later, separate subscript
      // assignment) sees a consistent, already-correct `count` and can use
      // the same strict, non-growing bounds check (see pop_array_args). A
      // size-0 operand (empty list literal `[]`) still works: siarray_new(0)
      // and count staying 0 is exactly right for it.
      DECLOPSTRUCT(op_oneindex);
      siheap_array_t *array = siarray_new(instr->index);
      array->count = instr->index;
      sistack_push(SIHEAP_PTRTONANBOX(array));
      ADVANCE_PCI();
    }

    case op_ldl_g:
    case op_ldl_f:
    case op_ldl_b: {
      DECLOPSTRUCT(op_oneindex);
      sinanbox_t v = sienv_get(sistate.env, instr->index);
      if (NANBOX_ISEMPTY(v)) {
        sifault(pynter_fault_uninitialised_load);
        return;
      }
      siheap_refbox(v);
      sistack_push(v);
      ADVANCE_PCI();
    }

    case op_stl_g:
    case op_stl_b:
    case op_stl_f: {
      DECLOPSTRUCT(op_oneindex);
      sinanbox_t v = sistack_pop();
      sienv_put(sistate.env, instr->index, v);
      ADVANCE_PCI();
    }

    case op_ldp_g:
    case op_ldp_f:
    case op_ldp_b: {
      DECLOPSTRUCT(op_twoindex);
      siheap_env_t *env = sienv_getparent(sistate.env, instr->envindex);
      if (!env) {
        sifault(pynter_fault_invalid_load);
        return;
      }
      sinanbox_t v = sienv_get(env, instr->index);
      if (NANBOX_ISEMPTY(v)) {
        sifault(pynter_fault_uninitialised_load);
        return;
      }
      siheap_refbox(v);
      sistack_push(v);
      ADVANCE_PCI();
    }

    case op_stp_g:
    case op_stp_b:
    case op_stp_f: {
      DECLOPSTRUCT(op_twoindex);
      siheap_env_t *env = sienv_getparent(sistate.env, instr->envindex);
      if (!env) {
        sifault(pynter_fault_invalid_load);
        return;
      }
      sinanbox_t v = sistack_pop();
      sienv_put(env, instr->index, v);
      ADVANCE_PCI();
    }

    case op_lda_g:
    case op_lda_b:
    case op_lda_f: {
      // Strings are subscriptable in Python (`s[i]`) but pop_array_args
      // below only ever accepts a genuine array -- peek at the container
      // (without popping yet) to route a string operand to string_index
      // instead, before falling through to the unchanged array path for
      // everything else. See string_index's own doc comment.
      sinanbox_t containerv = sistack_peek(1);
      if (NANBOX_ISPTR(containerv) && siheap_is_string(SIHEAP_NANBOXTOPTR(containerv))) {
        sinanbox_t indexv = sistack_pop();
        siheap_header_t *str_obj = SIHEAP_NANBOXTOPTR(sistack_pop());
        sinanbox_t loadv = string_index(str_obj, indexv);
        siheap_deref(str_obj);
        sistack_push(loadv);
        ADVANCE_PCONE();
      }

      siheap_array_t *array = NULL;
      address_t index = 0;
      pop_array_args(&array, &index);

      sinanbox_t loadv = siarray_get(array, index);
      siheap_refbox(loadv);
      siheap_deref(array);

      sistack_push(loadv);

      ADVANCE_PCONE();
    }

    case op_sta_g:
    case op_sta_b:
    case op_sta_f: {
      sinanbox_t storev = sistack_pop();
      siheap_array_t *array = NULL;
      address_t index = 0;
      pop_array_args(&array, &index);

      siarray_put(array, index, storev);
      siheap_deref(array);

      ADVANCE_PCONE();
    }

    case op_br_t:
    case op_br_f: {
      // py-slang's PVML compiler emits BRT/BRF for every if/elif condition,
      // while-loop condition, and conditional-expression (ternary) test - so
      // the NANBOX_ISBOOL check below is what enforces "Python §x only
      // allows boolean expressions" there (see e.g. docs/md/README_1.md's
      // "Conditional statements and conditional expressions" section), the
      // same rule the in-browser PVML interpreter's branchIfTrue/
      // branchIfFalse already enforce. Confirmed still in force here; see
      // py-slang issue #438.
      DECLOPSTRUCT(op_offset);
      sinanbox_t v = sistack_pop();
      if (!NANBOX_ISBOOL(v)) {
        sifault(pynter_fault_type);
        return;
      }
      if (NANBOX_BOOL(v) == (this_opcode == op_br_t)) {
        sistate.pc += instr->offset + sizeof(*instr);
        break;
      } else {
        ADVANCE_PCI();
      }
    }

    case op_br: {
      DECLOPSTRUCT(op_offset);
      sistate.pc += instr->offset + sizeof(*instr);
      break;
    }

    case op_jmp: {
      DECLOPSTRUCT(op_address);
      sistate.pc = SISTATE_ADDRTOPC(instr->address);
      break;
    }

    // Iterator opcodes: py-slang's Python-§3-only `for` loop grammar is
    // validated range()-only upstream (ForRangeOnlyValidator), so the only
    // value op_new_iter ever sees here is a range iterator range() itself
    // already produced — nothing else reaches this opcode, so this is
    // identity pass-through, not array-wrapping (contrast PVMLInterpreter's
    // browser-pathway NEWITER, which also handles arrays for chapter 4's
    // unrestricted `for`).
    case op_new_iter: {
      sinanbox_t v = sistack_pop();
      if (NANBOX_ISPTR(v) && ((siheap_header_t *) SIHEAP_NANBOXTOPTR(v))->type == sitype_iterator) {
        sistack_push(v);
        ADVANCE_PCONE();
      }
      sifault(pynter_fault_type);
      return;
    }

    // Same relative-branch shape as op_br_f (DECLOPSTRUCT(op_offset), taken
    // branch adds instr->offset + sizeof(*instr) to the PC) — py-slang's
    // assembler encodes FOR_ITER's operand identically to BRF/BR. Leaves the
    // iterator on the stack below the pushed value while going (matching
    // PVMLCompiler.visitForStmt's stack layout), pops + derefs it only on
    // exhaustion.
    case op_for_iter: {
      DECLOPSTRUCT(op_offset);
      sinanbox_t v = sistack_peek(0);
      if (!NANBOX_ISPTR(v) || ((siheap_header_t *) SIHEAP_NANBOXTOPTR(v))->type != sitype_iterator) {
        sifault(pynter_fault_type);
        return;
      }
      siheap_iterator_t *iter = (siheap_iterator_t *) SIHEAP_NANBOXTOPTR(v);
      const bool going = iter->step > 0 ? iter->current < iter->stop : iter->current > iter->stop;
      if (going) {
        sistack_push(NANBOX_WRAP_INT(iter->current));
        // Unsigned addition wraps (well-defined); signed overflow is UB.
        // current/step are both derived from arbitrary user-supplied
        // range() arguments, so current + step overflowing int32_t is
        // reachable (e.g. range(INT32_MAX - 1, INT32_MAX, 2): the first
        // iteration's increment already overflows), not just theoretical.
        iter->current = (int32_t) ((uint32_t) iter->current + (uint32_t) iter->step);
        ADVANCE_PCI();
      } else {
        siheap_derefbox(sistack_pop());
        sistate.pc += instr->offset + sizeof(*instr);
        break;
      }
    }

    case op_call:
    case op_call_t: {
      // There are three types of functions:
      // - regular PVM closures (those created by new.c)
      // - internal functions (represented in a NaNbox)
      // - internal continuations (used for streams)
      // each of them have slightly different ways to call them, so you end up
      // with three slightly different variants of the function call code
      DECLOPSTRUCT(op_call);

      // get the function object
      sinanbox_t fn_ptr = sistack_peek(instr->num_args);
      const bool is_tailcall = this_opcode == op_call_t;

      if (NANBOX_ISIFN(fn_ptr)) {
        if (do_internal_function(NANBOX_IFN_NUMBER(fn_ptr), instr->num_args, sizeof(*instr), NANBOX_IFN_TYPE(fn_ptr) == 0, is_tailcall, true)) {
          return;
        }
      } else if (NANBOX_ISPTR(fn_ptr)) {
        siheap_header_t *obj = SIHEAP_NANBOXTOPTR(fn_ptr);
        if (obj->type == sitype_function) {
          siheap_function_t *fn_obj = (siheap_function_t *) obj;

          // get the code
          const pvm_function_t *fn_code = fn_obj->code;

          // A rest param (`def f(a, *rest): ...`) is always the last of
          // num_args slots (see pvm_function_t's own doc comment) -- the
          // caller must supply at least the fixed ones, but may supply any
          // number beyond that; without one, the caller must match exactly,
          // as before.
          const uint8_t num_fixed = fn_code->has_rest_param ? fn_code->num_args - 1 : fn_code->num_args;
          const bool arity_ok = fn_code->has_rest_param
            ? instr->num_args >= num_fixed
            : instr->num_args == fn_code->num_args;
          if (!arity_ok) {
            sifault(pynter_fault_function_arity);
            return;
          }

          if (fn_code->num_args > fn_code->env_size) {
            sifault(pynter_fault_invalid_load);
            return;
          }

          // create the new environment
          siheap_env_t *new_env = sienv_new(fn_obj->env, fn_code->env_size);

          // Root new_env via sistate.env immediately -- it's the only
          // environment siheap_mark_sweep() scans, and every slot is
          // already a well-defined NANBOX_OFEMPTY() placeholder (sienv_new
          // itself initialises all of them), so marking it is safe at any
          // point from here on, even before the copies below run. Both
          // siarray_new() just below (for a rest param) and sistack_new()
          // further down call siheap_malloc(), which can trigger a GC --
          // until now, new_env (and anything already copied into it) was
          // reachable from no root at all, a real use-after-free/collected-
          // out-from-under-us risk. caller_env preserves the value
          // sistate.env held on entry, still needed below (to deref, and as
          // the callee frame's saved return environment).
          siheap_env_t *caller_env = sistate.env;
          sistate.env = new_env;

          // check we have enough arguments on the stack
          sistack_top -= instr->num_args;
          if (sistack_top < sistack_bottom) {
            sifault(pynter_fault_stack_underflow);
            return;
          }

          // copy the fixed arguments from the stack to the environment
          memcpy(new_env->entry, sistack_top, num_fixed*sizeof(sinanbox_t));

          if (fn_code->has_rest_param) {
            // Collect every argument from num_fixed onward into a single
            // fresh array bound to the last slot -- same ownership-transfer
            // semantics as the fixed-param memcpy above (no extra ref/deref:
            // these nanboxes are simply moving from "on the caller's stack"
            // to "inside this array"), populated the same way
            // sivmfn_prim_gen_list does (direct backing-store writes, count
            // set once at the end, since siarray_put's own bounds check
            // requires count to already be correct).
            uint8_t rest_count = instr->num_args - num_fixed;
            siheap_array_t *rest_arr = siarray_new(rest_count);
            for (uint8_t i = 0; i < rest_count; ++i) {
              rest_arr->data->data[i] = sistack_top[num_fixed + i];
            }
            rest_arr->count = rest_count;
            new_env->entry[num_fixed] = SIHEAP_PTRTONANBOX(rest_arr);
          }

          // pop the function off the caller's stack, and deref it at the same time
          siheap_derefbox(sistack_pop());

          // if tail call, we destroy the caller's stack now, and "return" to
          // the caller's caller. return_env is a local, not sistate.env --
          // sistate.env must keep pointing at new_env throughout (see above).
          siheap_env_t *return_env;
          if (is_tailcall) {
            siheap_deref(caller_env);
            sistack_destroy(&sistate.pc, &return_env);
          } else {
            // otherwise we advance to the return address
            sistate.pc += sizeof(*instr);
            return_env = caller_env;
          }

          // create the stack frame for the callee, which stores the return address and environment
          sistack_new(fn_code->stack_size, sistate.pc, return_env);

          // enter the function
          sistate.pc = &fn_code->code;
        } else if (obj->type == sitype_intcont) {
          siheap_intcont_t *fn_obj = (siheap_intcont_t *) obj;

          // continuations are zero-arity
          if (instr->num_args) {
            sifault(pynter_fault_function_arity);
            return;
          }

          // call the function
          sinanbox_t retv = fn_obj->fn(fn_obj->argc, fn_obj->argv);

          // pop the function off the stack
          // note: we've checked for arity above, there should be 0 arguments
          siheap_derefbox(sistack_pop());

          // if tail call, we destroy the caller's stack now, and "return" to the caller's caller
          if (is_tailcall) {
            siheap_deref(sistate.env);
            sistack_destroy(&sistate.pc, &sistate.env);
          } else {
            // otherwise we advance to the return address
            sistate.pc += sizeof(*instr);
          }

          sistack_push(retv);

          // tail call from main
          if (is_tailcall && !sistate.pc) {
            return;
          }
        } else {
          sifault(pynter_fault_type);
          return;
        }
      }
      break;
    }

    case op_call_v:
    case op_call_t_v:
    case op_call_p:
    case op_call_t_p: {
      DECLOPSTRUCT(op_call_internal);
      const bool is_primitive = this_opcode == op_call_p || this_opcode == op_call_t_p;
      const bool is_tailcall = this_opcode == op_call_t_v || this_opcode == op_call_t_p;

      if (do_internal_function(instr->id, instr->num_args, sizeof(*instr), is_primitive, is_tailcall, false)) {
        return;
      }

      break;
    }

    case op_ret_g:
    case op_ret_f:
    case op_ret_b: {
      // pop the return value
      sinanbox_t v = sistack_pop();

      // destroy this stack frame, and return to the caller
      siheap_deref(sistate.env);
      sistack_destroy(&sistate.pc, &sistate.env);

      // push the return value onto the caller's stack
      sistack_push(v);

      // return from top-level (main); exit loop
      if (!sistate.pc) {
        return;
      }

      break;
    }

    case op_ret_u:
    case op_ret_n:
      // destroy this stack frame, and return to the caller
      siheap_deref(sistate.env);
      sistack_destroy(&sistate.pc, &sistate.env);

      // push the return value onto the caller's stack
      if (this_opcode == op_ret_u) {
        sistack_push(NANBOX_OFUNDEF());
      } else {
        sistack_push(NANBOX_OFNULL());
      }

      // return from top-level (main); exit loop
      if (!sistate.pc) {
        return;
      }

      break;

    case op_dup: {
      sinanbox_t v = sistack_peek(0);
      siheap_refbox(v);
      sistack_push(v);
      ADVANCE_PCONE();
    }

    case op_newenv: {
      DECLOPSTRUCT(op_oneindex);
      siheap_env_t *new_env = sienv_new(sistate.env, instr->index);
      siheap_deref(sistate.env);
      sistate.env = new_env;
      ADVANCE_PCI();
    }

    case op_popenv: {
      siheap_env_t *old_env = sistate.env;
      sistate.env = old_env->parent;
      siheap_ref(sistate.env);
      siheap_deref(old_env);
      ADVANCE_PCONE();
    }

    default:
      SIBUGV("Invalid instruction %02x at address 0x%tx\n", this_opcode, SISTATE_CURADDR);
      sifault(pynter_fault_invalid_program);
      break;
    }

  }
}

/**
 * Executes a PVM function.
 *
 * This is used by the main entrypoint in main.c, as well as by primitive
 * functions that need to execute functions given to it (e.g. map).
 */
sinanbox_t siexec(const pvm_function_t *fn, siheap_env_t *parent_env, uint8_t argc, sinanbox_t *argv) {
  siheap_env_t *old_env = sistate.env;
  const opcode_t *old_pc = sistate.pc;

  if (fn->env_size < argc) {
    sifault(pynter_fault_invalid_load);
    return NANBOX_OFEMPTY();
  }

  sistack_limit++; // create one entry for the return value
  sistate.env = sienv_new(parent_env, fn->env_size);
  sistack_new(fn->stack_size, NULL, old_env);
  if (argc) {
    memcpy(sistate.env->entry, argv, argc*sizeof(sinanbox_t));
  }
  sistate.pc = &fn->code;

  main_loop();

  sinanbox_t ret = sistack_top == sistack_bottom ? NANBOX_OFEMPTY() : *(--sistack_top);
  sistate.env = old_env;
  sistate.pc = old_pc;
  sistack_limit--;

  return ret;
}

void sistop(void) {
  sistate.running = false;
  sistate.fault_reason = pynter_fault_stopped;
  sistate.pc = NULL;
  sistate.program = NULL;
  sistate.program_end = NULL;
  sistate.env = NULL;
}
