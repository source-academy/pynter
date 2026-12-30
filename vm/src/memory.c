#include <pynter/config.h>

#include <string.h>

#include <pynter/heap.h>
#include <pynter/heap_obj.h>
#include <pynter/stack.h>
#include <pynter/vm.h>
#include <pynter/nanbox.h>

#ifdef PYNTER_STATIC_HEAP
unsigned char siheap[PYNTER_HEAP_SIZE] __attribute__((aligned(8))) = { 0 };
#else
unsigned char *siheap = NULL;
size_t siheap_size = 0;
#endif

#ifdef PYNTER_DEBUG
bool siheap_sweeping = 0;
#endif

siheap_free_t *siheap_first_free = NULL;

sinanbox_t sistack[PYNTER_STACK_ENTRIES];

sinanbox_t *sistack_bottom = sistack;
sinanbox_t *sistack_limit = sistack;
sinanbox_t *sistack_top = sistack;

/**
 * Runs the destructor for the given heap object.
 *
 * The destructor typically just decrements the reference counts
 * of objects referred to by the given object.
 */
void siheap_mdestroy(siheap_header_t *ent) {
  if (ent->flag_destroying) {
    return;
  }
  ent->flag_destroying = true;
  switch (ent->type) {
  case sitype_env:
    sienv_destroy((siheap_env_t *) ent);
    break;
  case sitype_strpair:
    sistrpair_destroy((siheap_strpair_t *) ent);
    break;
  case sitype_array:
    siarray_destroy((siheap_array_t *) ent);
    break;
  case sitype_function:
    sifunction_destroy((siheap_function_t *) ent);
    break;
  case sitype_intcont:
    siintcont_destroy((siheap_intcont_t *) ent);
    break;
  case sitype_iterator:
    siiterator_destroy((siheap_iterator_t *) ent);
    break;
  case sitype_complex:
    sicomplex_destroy((siheap_complex_t *) ent);
    break;
  case sitype_array_data:
  case sitype_frame:
  case sitype_strconst:
  case sitype_string:
    break;
  default:
  case sitype_empty:
  case sitype_free:
    SIBUGV("Attempting to destroy object of type %d\n", ent->type);
    assert(false);
    break;
  }
}

static void siheap_mark(siheap_header_t *vent);

static inline void siheap_markbox(sinanbox_t ent) {
  if (NANBOX_ISPTR(ent)) {
    siheap_mark(SIHEAP_NANBOXTOPTR(ent));
  }
}

static void siheap_mark(siheap_header_t *vent) {
  if (!SIHEAP_INRANGE(vent) || ((unsigned char *) vent) < siheap) {
    return;
  }

  if (!vent->flag_marked) {
#if PYNTER_DEBUG_LOGLEVEL >= 2
    SIDEBUG("Marking object ");
    SIDEBUG_HEAPOBJ(vent);
    SIDEBUG("\n");
#endif

    // object is unmarked; mark it
    vent->flag_marked = true;

    // mark any children
    switch (vent->type) {
    case sitype_function:
      siheap_mark(&((siheap_function_t *) vent)->env->header);
      break;
    case sitype_frame:
      siheap_mark(&((siheap_frame_t *) vent)->saved_env->header);
      break;
    case sitype_env: {
      siheap_env_t *env = (siheap_env_t *) vent;
      for (size_t i = 0; i < env->entry_count; i++) {
        siheap_markbox(env->entry[i]);
      }
      siheap_mark(&env->parent->header);
      break;
    }
    case sitype_array: {
      siheap_array_t *a = (siheap_array_t *) vent;
      for (address_t i = 0; i < a->count; ++i) {
        siheap_markbox(a->data->data[i]);
      }
      siheap_mark(&a->data->header);
      break;
    }
    case sitype_intcont: {
      siheap_intcont_t *a = (siheap_intcont_t *) vent;
      for (address_t i = 0; i < a->argc; ++i) {
        siheap_markbox(a->argv[i]);
      }
      break;
    }
    case sitype_strpair: {
      siheap_strpair_t *a = (siheap_strpair_t *) vent;
      siheap_mark(a->left);
      if (a->right) {
        siheap_mark(a->right);
      }
      break;
    }
    case sitype_array_data:
    case sitype_strconst:
    case sitype_string:
    case sitype_iterator:
    case sitype_complex:
      // These types have no children, no need to do anything
      break;
    case sitype_free:
      SIBUGM("Attempting to mark free block\n");
      break;
    case sitype_empty:
    default:
      SIBUGV("Unknown type %d\n", vent->type);
      break;
    }
  }
}

static inline void siheap_sweep(void) {
#ifdef PYNTER_DEBUG
  siheap_sweeping = 1;
#endif
  siheap_header_t *curr = (siheap_header_t *) siheap;
  while (SIHEAP_INRANGE(curr)) {
    if (!curr->flag_marked && curr->type != sitype_free) {
      curr->refcount = 0;
#if PYNTER_DEBUG_LOGLEVEL >= 2
      SIDEBUG("Sweeping object ");
      SIDEBUG_HEAPOBJ(curr);
      SIDEBUG("\n");
#endif
      curr = siheap_mfree(curr);
    } else {
      curr->flag_marked = false;
    }
    curr = siheap_next(curr);
  }
#ifdef PYNTER_DEBUG
  siheap_sweeping = 0;
#endif
}

static inline void siheap_adjust(void *child, int delta) {
  if (child) {
    ((siheap_header_t *) child)->refcount += delta;
  }
}

static inline void siheap_adjustbox(sinanbox_t v, int delta) {
  if (NANBOX_ISPTR(v)) {
    siheap_adjust(SIHEAP_NANBOXTOPTR(v), delta);
  }
}

// Adds `delta` to the reference count of everything that siheap_mark follows from `obj`.
static void siheap_adjust_children(siheap_header_t *obj, int delta) {
  switch (obj->type) {
  case sitype_function:
    siheap_adjust(((siheap_function_t *) obj)->env, delta);
    break;
  case sitype_frame:
    siheap_adjust(((siheap_frame_t *) obj)->saved_env, delta);
    break;
  case sitype_env: {
    siheap_env_t *env = (siheap_env_t *) obj;
    for (size_t i = 0; i < env->entry_count; i++) {
      siheap_adjustbox(env->entry[i], delta);
    }
    siheap_adjust(env->parent, delta);
    break;
  }
  case sitype_array: {
    siheap_array_t *a = (siheap_array_t *) obj;
    for (address_t i = 0; i < a->count; ++i) {
      siheap_adjustbox(a->data->data[i], delta);
    }
    siheap_adjust(a->data, delta);
    break;
  }
  case sitype_intcont: {
    siheap_intcont_t *a = (siheap_intcont_t *) obj;
    for (address_t i = 0; i < a->argc; ++i) {
      siheap_adjustbox(a->argv[i], delta);
    }
    break;
  }
  case sitype_strpair: {
    siheap_strpair_t *a = (siheap_strpair_t *) obj;
    siheap_adjust(a->left, delta);
    siheap_adjust(a->right, delta);
    break;
  }
  case sitype_array_data:
  case sitype_strconst:
  case sitype_string:
  case sitype_iterator:
  case sitype_complex:
  case sitype_free:
  case sitype_empty:
  default:
    break;
  }
}

/**
 * Marks what is referred to from outside the heap: the operands and the partly built values that C
 * code holds are on no stack and in no environment, but it counts its references to them. So an object
 * with more references than the heap accounts for is a root. A cycle that nothing else refers to has
 * none left over, and is collected.
 */
static void siheap_mark_held(void) {
  for (siheap_header_t *obj = (siheap_header_t *) siheap; SIHEAP_INRANGE(obj); obj = siheap_next(obj)) {
    siheap_adjust_children(obj, -1);
  }
  // Marking does not look at the counts, so it can go on while they are lowered.
  for (siheap_header_t *obj = (siheap_header_t *) siheap; SIHEAP_INRANGE(obj); obj = siheap_next(obj)) {
    if (obj->type != sitype_free && obj->refcount) {
      siheap_mark(obj);
    }
  }
  for (siheap_header_t *obj = (siheap_header_t *) siheap; SIHEAP_INRANGE(obj); obj = siheap_next(obj)) {
    siheap_adjust_children(obj, 1);
  }
}

void siheap_mark_sweep(void) {
   siheap_mark_held();
   sinanbox_t *curr = sistack_top - 1;
   while (curr >= sistack) {
      siheap_markbox(*(curr--));
   }
   siheap_mark(&sistate.env->header);
   siheap_sweep();
}

void siheap_recover(void *root) {
  siheap_header_t *const root_obj = (siheap_header_t *) root;
  for (siheap_header_t *obj = (siheap_header_t *) siheap; SIHEAP_INRANGE(obj); obj = siheap_next(obj)) {
    obj->flag_marked = false;
  }
  siheap_mark(root_obj);
  for (siheap_header_t *obj = (siheap_header_t *) siheap; SIHEAP_INRANGE(obj); obj = siheap_next(obj)) {
    obj->refcount = 0;
#ifdef PYNTER_DEBUG_MEMORY_CHECK
    obj->internal_refcount = 0;
#endif
  }
  for (siheap_header_t *obj = (siheap_header_t *) siheap; SIHEAP_INRANGE(obj); obj = siheap_next(obj)) {
    if (obj->flag_marked) {
      siheap_adjust_children(obj, 1);
    }
  }
  root_obj->refcount += 1;
  siheap_intref(root_obj);

  // No destructors: the counts above already leave out what the garbage refers to.
  siheap_header_t *curr = (siheap_header_t *) siheap;
  while (SIHEAP_INRANGE(curr)) {
    if (curr->flag_marked) {
      curr->flag_marked = curr->flag_destroying = curr->flag_displayed = false;
    } else if (curr->type != sitype_free) {
      curr = siheap_mfree_inner(curr);
    }
    curr = siheap_next(curr);
  }
}

void sistack_init(void) {
  sistack_bottom = sistack;
  sistack_limit = sistack;
  sistack_top = sistack;
}

static address_t sizeof_strobj(siheap_header_t *obj) {
  switch (obj->type) {
  case sitype_strconst: {
    siheap_strconst_t *v = (siheap_strconst_t *) obj;
    return v->string->length - 1;
  }

  case sitype_strpair: {
    siheap_strpair_t *v = (siheap_strpair_t *) obj;
    return sizeof_strobj(v->left) + (v->right ? sizeof_strobj(v->right) : 0);
  }

  case sitype_string: {
    siheap_string_t *v = (siheap_string_t *) obj;
    return v->size - 1;
  }

  case sitype_intcont:
  case sitype_array_data:
  case sitype_empty:
  case sitype_frame:
  case sitype_free:
  case sitype_env:
  case sitype_array:
  case sitype_function:
  case sitype_iterator:
  case sitype_complex:
  default:
    SIBUGM("Unknown string type\n");
    sifault(pynter_fault_internal_error);
    break;
  }
}

static void write_strobj(siheap_header_t *obj, char **to) {
  if (!obj) {
    return;
  }
  switch (obj->type) {
  case sitype_strconst: {
    siheap_strconst_t *v = (siheap_strconst_t *) obj;
    const address_t size = v->string->length - 1;
    memcpy(*to, v->string->data, size);
    *to += size;
    return;
  }

  case sitype_strpair: {
    siheap_strpair_t *v = (siheap_strpair_t *) obj;
    write_strobj(v->left, to);
    write_strobj(v->right, to);
    return;
  }

  case sitype_string: {
    siheap_string_t *v = (siheap_string_t *) obj;
    const address_t size = v->size - 1;
    memcpy(*to, v->string, size);
    *to += size;
    return;
  }

  case sitype_intcont:
  case sitype_array_data:
  case sitype_empty:
  case sitype_frame:
  case sitype_free:
  case sitype_env:
  case sitype_array:
  case sitype_function:
  case sitype_iterator:
  case sitype_complex:
  default:
    SIBUGM("Unknown string type\n");
    sifault(pynter_fault_internal_error);
    break;
  }
}

siheap_string_t *sistrpair_flatten(siheap_strpair_t *obj) {
  if (!obj->right) {
    return (siheap_string_t *) obj->left;
  }

  address_t strsize = sizeof_strobj(&obj->header);
  siheap_string_t *string = sistring_new(strsize + 1);

  char *to = string->string;
  write_strobj(&obj->header, &to);
  *to = '\0';

  siheap_deref(obj->left);
  siheap_deref(obj->right);

  obj->left = &string->header;
  obj->right = NULL;
  return string;
}

siheap_header_t *siheap_mrealloc(siheap_header_t *ent, size_t newsize) {
  newsize = SIHEAP_ROUNDUP(newsize);
  if (newsize > PYNTER_HEAP_SIZE) {
    sifault(pynter_fault_out_of_memory);
  }
  if (ent->size >= newsize) {
    // we don't support shrinking currently
    return ent;
  }

  siheap_header_t *next = siheap_next(ent);
  if (SIHEAP_INRANGE(next) && next->type == sitype_free && ent->size + next->size >= newsize) {
    // the next block is free and large enough

    // do the allocation on the block
    siheap_malloc_split((siheap_free_t *) next, newsize - ent->size, ent->type);

    // now merge our two heap blocks
    ent->size += next->size;
    siheap_fix_next(ent);

    return ent;
  }

  // the next block is not free and/or not large enough

  // store the type, refcount and size of the current block
#ifdef PYNTER_DEBUG_MEMORY_CHECK
  uint16_t orig_internal_refcount = ent->internal_refcount;
#endif
  siheap_type_t orig_type = ent->type;
  uint16_t orig_refcount = ent->refcount;
  address_t orig_size = ent->size;

  // if the previous node is a free block, then we free BEFORE malloc
  // so there is a chance that the new merged free block is large enough
  // we cannot do this all the time as in some cases (if a new free node is
  // constructed in our current memory block) our array data will be overwritten
  const bool free_first = ((unsigned char *) ent->prev_node) >= siheap
    && ent->prev_node->type == sitype_free;
  ent->refcount = 0;

  if (free_first) {
    siheap_mfree_inner(ent);
  }

  // now allocate a new block with the new size and original type
  siheap_header_t *new_alloc = siheap_malloc(newsize, orig_type);

  // move the contents over from the old block
  memmove(new_alloc + 1, ent + 1, orig_size - sizeof(siheap_header_t));

  if (!free_first) {
    siheap_mfree_inner(ent);
  }
  // restore the refcount
  new_alloc->refcount = orig_refcount;
#ifdef PYNTER_DEBUG_MEMORY_CHECK
  new_alloc->internal_refcount = orig_internal_refcount;
#endif

  return new_alloc;
}
