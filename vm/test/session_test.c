// Runs the chunks of a session, in the order given, and prints what each prints and its fault, if any.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <pynter.h>

static unsigned char code[0x10000];
static unsigned char heap[0x10000];

static void print_string(const char *s, bool is_error) { (void) is_error; printf("%s", s); }
static void print_integer(int32_t v, bool is_error) { (void) is_error; printf("%d", v); }
static void print_float(sifloat_t v, bool is_error) { (void) is_error; printf("%f", v); }
static void print_flush(bool is_error) { (void) is_error; printf("\n"); }

int main(int argc, char *argv[]) {
  pynter_printer_string = print_string;
  pynter_printer_integer = print_integer;
  pynter_printer_float = print_float;
  pynter_printer_flush = print_flush;
  pynter_setup_heap(heap, sizeof(heap));

  size_t end = 0;
  for (int i = 1; i < argc; ++i) {
    // Each chunk is assembled to lie at the next multiple of 4.
    const size_t offset = (end + 3) & ~(size_t) 3;
    FILE *file = fopen(argv[i], "rb");
    if (!file) {
      perror(argv[i]);
      return 1;
    }
    end = offset + fread(code + offset, 1, sizeof(code) - offset, file);
    fclose(file);

    pynter_value_t result;
    const pynter_fault_t fault = pynter_session_run(code, offset, end, &result);
    if (fault) {
      printf("fault %d\n", fault);
    }
  }
  return 0;
}
