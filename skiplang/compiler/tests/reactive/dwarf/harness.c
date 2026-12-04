#include <stdint.h>
#include <string.h>
long f(void* arr, void* str, long a, double b, void* obj);
/* Array: [pad32][len32][vtable] data...  -> len at data-12 */
static struct {
  uint32_t pad, len;
  void* vt;
  long d[3];
} A = {0, 3, 0, {10, 20, 30}};
/* String 64-bit: [hash32][size32] data -> size at data-4 */
static struct {
  uint32_t hash, size;
  char d[8];
} S = {0, 5, "hello"};
static struct {
  void* vt;
  long x;
  double y;
} O = {0, 42, 2.5};
int main(void) {
  return (int)f(A.d, S.d, 7, 1.5, &O.x) & 0;
}
