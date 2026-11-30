// Separate translation unit supplying a strong SKIP_string_hash_version = 2
// definition to verify that the linker overrides string.c's weak default of 1.
#include <stdint.h>

uint32_t SKIP_string_hash_version = 2;
