// Non-regression tests for obstack allocation layout (no spare 8-byte word on
// small objects, spare word retained on large pages), iterative range-checked
// sk_get_obstack_idx, and SKIP_copy_with_pages (multi-page graphs exceeding
// the 4-slot page cache, range filtering, <=64 and >64 word objects, strings,
// and large-page unlinking + cache invalidation).
#define SKIP64 1
#define PAGE_SIZE 4096
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#include "../copy.c"
#include "../obstack.c"
#include "../runtime.c"
#include "../stack.c"
#include "../string.c"

static size_t live_bytes;
static int expect_throw;
static int32_t last_throw_code;
static jmp_buf throw_env;

void* sk_malloc(size_t size) {
  void* result = malloc(size);
  assert(result);
  live_bytes += size;
  return result;
}
void sk_free_size(void* value, size_t size) {
  assert(live_bytes >= size);
  live_bytes -= size;
  free(value);
}
__attribute__((noreturn)) void SKIP_throw_cruntime(int32_t code) {
  if (expect_throw) {
    last_throw_code = code;
    longjmp(throw_env, 1);
  }
  abort();
}

typedef struct Node {
  void* left;
  void* right;
  size_t value;
} Node;

static struct {
  SKIP_gc_type_t type;
  SkipInt mask;
} node_type;
static void* node_vtable[2] = {NULL, &node_type};

static struct {
  SKIP_gc_type_t type;
  SkipInt mask;
} array_type;
static void* array_vtable[2] = {NULL, &array_type};

enum { WIDE_WORDS = 72 };
static struct {
  SKIP_gc_type_t type;
  SkipInt masks[2];
} wide_type;
static void* wide_vtable[2] = {NULL, &wide_type};

static Node* alloc_node(void* left, void* right, size_t value) {
  char* storage = SKIP_Obstack_alloc(sizeof(void*) + sizeof(Node));
  *(void***)storage = node_vtable;
  Node* n = (Node*)(storage + sizeof(void*));
  *n = (Node){left, right, value};
  return n;
}

static void** alloc_ptr_array(size_t count) {
  sk_array_t* storage = (sk_array_t*)SKIP_Obstack_alloc(sizeof(sk_array_t) +
                                                        count * sizeof(void*));
  storage->length = (uint32_t)count;
  storage->vtable = array_vtable;
  memset(storage->data, 0, count * sizeof(void*));
  return (void**)storage->data;
}

static void** alloc_wide(void) {
  char* storage =
      SKIP_Obstack_alloc(sizeof(void*) + WIDE_WORDS * sizeof(void*));
  *(void***)storage = wide_vtable;
  void** fields = (void**)(storage + sizeof(void*));
  memset(fields, 0, WIDE_WORDS * sizeof(void*));
  return fields;
}

static char* alloc_string(const char* text, size_t len) {
  char* s = sk_string_alloc((uint32_t)len);
  memcpy(s, text, len);
  s[len] = '\0';
  sk_string_set_hash(s);
  return s;
}

static void check_small_alloc_no_spare_word(void) {
  sk_saved_obstack_t* region = SKIP_new_Obstack();

  // First small allocation starts directly at page->user_data (no 8-byte gap).
  char* p0 = SKIP_Obstack_alloc(16);
  assert(p0 == page->user_data);

  // Subsequent small allocations are tightly packed to 8-byte multiples.
  char* p1 = SKIP_Obstack_alloc(24);
  assert(p1 == p0 + 16);
  char* p2 = SKIP_Obstack_alloc(17);
  assert(p2 == p1 + 24);
  char* p3 = SKIP_Obstack_alloc(32);
  assert(p3 == p2 + 24);

  // Large allocations still reserve an 8-byte spare word ahead of the object.
  size_t large_size = PAGE_SIZE + 64;
  char* lp = SKIP_Obstack_alloc(large_size);
  sk_obstack_t* lpage = page->previous;
  assert(lpage != NULL);
  assert(sk_is_large_page(lpage));
  assert(lp == lpage->user_data + 8);
  assert(lpage->size == sizeof(sk_obstack_t) + large_size + 8);
  memset(lp, 0xab, large_size);

  // Boundary size: fits only without the spare word, so promoted to large page.
  size_t boundary = (PAGE_SIZE - sizeof(sk_obstack_t)) & ~(size_t)7;
  char* bp = SKIP_Obstack_alloc(boundary);
  sk_obstack_t* bpage = page->previous;
  assert(sk_is_large_page(bpage));
  assert(bp == bpage->user_data + 8);
  memset(bp, 0xcd, boundary);

  // Zero-size allocations must still advance `head` so pointers do not alias.
  char* z0 = SKIP_Obstack_alloc(0);
  char* z1 = SKIP_Obstack_alloc(0);
  char* z2 = SKIP_Obstack_alloc(16);
  assert(z1 == z0 + 8);
  assert(z2 == z1 + 8);

  // Huge sizes near SIZE_MAX must throw ERROR_OUT_OF_MEMORY instead of
  // wrapping `(size + 7) & ~7` or `head + size`.
  const size_t overflow_sizes[] = {
      SIZE_MAX,
      SIZE_MAX - 1,
      SIZE_MAX - 7,
      SIZE_MAX - 8 - sizeof(sk_obstack_t) - 6,
  };
  for (size_t i = 0; i < sizeof(overflow_sizes) / sizeof(overflow_sizes[0]);
       i++) {
    expect_throw = 1;
    last_throw_code = 0;
    if (setjmp(throw_env) == 0) {
      (void)SKIP_Obstack_alloc(overflow_sizes[i]);
      abort();
    }
    expect_throw = 0;
    assert(last_throw_code == ERROR_OUT_OF_MEMORY);
  }

  SKIP_destroy_Obstack(region);
  SKIP_Obstack_trim_pool();
  assert(live_bytes == 0);

  // First allocation on an uninitialized obstack (`page == NULL`) must work
  // for both small and large allocations without NULL pointer arithmetic UB or
  // NULL dereference in sk_obstack_attach_page.
  assert(page == NULL && SKIP_obstack_head == NULL && SKIP_obstack_end == NULL);
  char* uninit_small = SKIP_Obstack_alloc(16);
  assert(uninit_small != NULL);
  memset(uninit_small, 0x11, 16);
  SKIP_destroy_Obstack(NULL);
  SKIP_Obstack_trim_pool();
  assert(live_bytes == 0 && page == NULL && SKIP_obstack_head == NULL &&
         SKIP_obstack_end == NULL);

  char* uninit_large = SKIP_Obstack_alloc(PAGE_SIZE + 64);
  assert(uninit_large != NULL);
  memset(uninit_large, 0x22, PAGE_SIZE + 64);
  SKIP_destroy_Obstack(NULL);
  SKIP_Obstack_trim_pool();
  assert(live_bytes == 0 && page == NULL && SKIP_obstack_head == NULL &&
         SKIP_obstack_end == NULL);
}

static void check_get_obstack_idx(void) {
  assert(sk_get_obstack_idx((char*)0x1000, NULL, 0) == (size_t)-1);
  assert(sk_get_obstack_idx((char*)0x1000, NULL, 4) == (size_t)-1);

  sk_saved_obstack_t* region = SKIP_new_Obstack();
  for (size_t i = 0; i < 31; i++) {
    sk_new_page();
    if (i % 7 == 0) {
      (void)SKIP_Obstack_alloc(PAGE_SIZE + 128);
    }
  }

  size_t count = sk_get_nbr_pages(page, region->page);
  assert(count > 32);
  sk_cell_t* pages = sk_get_pages(page, count);

  assert(sk_get_obstack_idx(NULL, pages, count) == (size_t)-1);
  assert(sk_get_obstack_idx((char*)pages[0].key - 1, pages, count) ==
         (size_t)-1);
  assert(sk_get_obstack_idx((char*)pages[0].key - 4096, pages, count) ==
         (size_t)-1);
  assert(sk_get_obstack_idx((char*)pages[count - 1].value, pages, count) ==
         (size_t)-1);
  assert(sk_get_obstack_idx((char*)pages[count - 1].value + 4096, pages,
                            count) == (size_t)-1);

  for (size_t i = 0; i < count; i++) {
    char* start = (char*)pages[i].key;
    char* end_p = (char*)pages[i].value;
    char* mid = start + (size_t)(end_p - start) / 2;
    assert(sk_get_obstack_idx(start, pages, count) == i);
    assert(sk_get_obstack_idx(mid, pages, count) == i);
    assert(sk_get_obstack_idx(end_p - 1, pages, count) == i);
    if (i + 1 < count && end_p < (char*)pages[i + 1].key) {
      assert(sk_get_obstack_idx(end_p, pages, count) == (size_t)-1);
    }
  }

  // Collapse a middle page and the last page (simulating large-page adoption):
  // lookups inside collapsed pages must miss while remaining pages still hit.
  size_t mid_idx = count / 2;
  size_t last_idx = count - 1;
  char* mid_probe = (char*)pages[mid_idx].key + 64;
  char* last_probe = (char*)pages[last_idx].key + 64;
  pages[mid_idx].value = (uint64_t)pages[mid_idx].key;
  pages[last_idx].value = (uint64_t)pages[last_idx].key;
  assert(sk_get_obstack_idx(mid_probe, pages, count) == (size_t)-1);
  assert(sk_get_obstack_idx(last_probe, pages, count) == (size_t)-1);
  for (size_t i = 0; i < count; i++) {
    if (i == mid_idx || i == last_idx) continue;
    assert(sk_get_obstack_idx((char*)pages[i].key + 64, pages, count) == i);
  }

  sk_free_size(pages, sizeof(sk_cell_t) * count);
  SKIP_destroy_Obstack(region);
  SKIP_Obstack_trim_pool();
  assert(live_bytes == 0);
}

static void check_multipage_copy_and_large_page_cache_invalidation(void) {
  sk_saved_obstack_t* outer = SKIP_new_Obstack();
  Node* old_node = alloc_node(NULL, NULL, 9001);
  char* old_str = alloc_string("older-region-string", 19);

  sk_saved_obstack_t* region = SKIP_new_Obstack();

  // Spread small nodes across 10 separate pages (> 4-slot recent-page cache).
  enum { NUM_SMALL_PAGES = 10 };
  Node* chain[NUM_SMALL_PAGES];
  char* strs[NUM_SMALL_PAGES];
  for (size_t i = 0; i < NUM_SMALL_PAGES; i++) {
    sk_new_page();
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "page-%zu", i);
    strs[i] = alloc_string(buf, (size_t)len);
    chain[i] =
        alloc_node(i == 0 ? (void*)old_node : (void*)chain[i - 1], strs[i], i);
  }
  // Cycle across distant pages.
  chain[0]->left = chain[NUM_SMALL_PAGES - 1];

  // Shared DAG node.
  sk_new_page();
  Node* shared = alloc_node(old_node, old_str, 777);

  // Large pointer arrays (> PAGE_SIZE each) and a large string (> PAGE_SIZE).
  size_t large_len = (PAGE_SIZE / sizeof(void*)) + 32;
  void** large1 = alloc_ptr_array(large_len);
  void** large2 = alloc_ptr_array(large_len);
  size_t large_str_len = PAGE_SIZE + 128;
  char* large_str_buf = malloc(large_str_len);
  assert(large_str_buf);
  memset(large_str_buf, 'Z', large_str_len);
  char* large_str = alloc_string(large_str_buf, large_str_len);
  free(large_str_buf);

  // Wire large1 with a self-reference, cross-references to small pages,
  // older data, large2, and large_str so large1 and large_str are popped
  // multiple times during SKIP_copy_with_pages (testing cache invalidation).
  large1[0] = large1;
  large1[1] = chain[NUM_SMALL_PAGES - 1];
  large1[2] = shared;
  large1[3] = old_node;
  large1[4] = large2;
  large1[5] = large_str;
  large1[large_len - 1] = chain[3];

  large2[0] = large1;
  large2[1] = shared;
  large2[2] = large_str;
  large2[3] = old_str;
  large2[large_len - 1] = chain[7];

  // Wide object (> 64 words) exercising both mask word 0 and mask word 1
  // with a mix of older pointers, small-page pointers, and large pages.
  sk_new_page();
  void** wide = alloc_wide();
  wide[0] = old_node;
  wide[31] = large1;
  wide[32] = shared;
  wide[63] = chain[5];
  wide[64] = large2;
  wide[70] = large_str;
  wide[33] = (void*)(uintptr_t)0xdeadbeefcafebabeULL;  // non-ref scalar

  // Root referencing large1, large2, large_str, wide, shared, and chain
  // directly — several aliases point to the same large pages immediately
  // after one another to stress the 4-slot cache invalidation path.
  void** root = alloc_ptr_array(10);
  root[0] = large1;
  root[1] = large1;  // back-to-back alias to just-unlinked large page
  root[2] = chain[NUM_SMALL_PAGES - 1];
  root[3] = wide;
  root[4] = large2;
  root[5] = large2;  // back-to-back alias
  root[6] = large_str;
  root[7] = large_str;  // back-to-back alias to large string
  root[8] = shared;
  root[9] = old_node;

  void** copied = (void**)SKIP_destroy_Obstack_with_value(region, root);

  // Root moved to outer region; large pages were adopted in place.
  assert(copied != root);
  assert(copied[0] == large1);
  assert(copied[1] == large1);
  assert(copied[4] == large2);
  assert(copied[5] == large2);
  assert(copied[6] == large_str);
  assert(copied[7] == large_str);
  assert(copied[9] == old_node);

  // Verify vtables and string sizes on adopted large pages were restored.
  assert(container_of((char*)large1, sk_class_inst_t, data)->vtable ==
         array_vtable);
  assert(container_of((char*)large2, sk_class_inst_t, data)->vtable ==
         array_vtable);
  assert(get_sk_string(large_str)->size == large_str_len);
  assert(large_str[0] == 'Z' && large_str[large_str_len - 1] == 'Z' &&
         large_str[large_str_len] == '\0');

  // Verify shared DAG object & older references.
  Node* c_shared = (Node*)copied[8];
  assert(c_shared != shared);
  assert(c_shared->value == 777);
  assert(c_shared->left == old_node && old_node->value == 9001);
  assert(c_shared->right == old_str &&
         memcmp(old_str, "older-region-string", 20) == 0);

  // Verify copied small-page chain and cycle.
  Node* c_top = (Node*)copied[2];
  assert(c_top != chain[NUM_SMALL_PAGES - 1]);
  Node* cur = c_top;
  for (size_t i = NUM_SMALL_PAGES; i != 0; i--) {
    char expected[32];
    int len = snprintf(expected, sizeof(expected), "page-%zu", i - 1);
    assert(cur->value == i - 1);
    assert(get_sk_string((char*)cur->right)->size == (uint32_t)len);
    assert(memcmp(cur->right, expected, (size_t)len + 1) == 0);
    cur = (Node*)cur->left;
  }
  assert(cur == c_top);

  // Verify large-page internal pointers were rewritten to copied objects.
  assert(large1[0] == large1);
  assert(large1[1] == c_top);
  assert(large1[2] == c_shared);
  assert(large1[3] == old_node);
  assert(large1[4] == large2);
  assert(large1[5] == large_str);
  assert(((Node*)large1[large_len - 1])->value == 3);

  assert(large2[0] == large1);
  assert(large2[1] == c_shared);
  assert(large2[2] == large_str);
  assert(large2[3] == old_str);
  assert(((Node*)large2[large_len - 1])->value == 7);

  // Verify wide object fields (both mask words and non-ref scalar).
  void** c_wide = (void**)copied[3];
  assert(c_wide != wide);
  assert(c_wide[0] == old_node);
  assert(c_wide[31] == large1);
  assert(c_wide[32] == c_shared);
  assert(((Node*)c_wide[63])->value == 5);
  assert(c_wide[64] == large2);
  assert(c_wide[70] == large_str);
  assert(c_wide[33] == (void*)(uintptr_t)0xdeadbeefcafebabeULL);

  // Destroying outer must free every adopted large page and copied page cleanly
  // (catches double-attach / cycles in the destination obstack page list).
  SKIP_destroy_Obstack(outer);
  SKIP_Obstack_trim_pool();
  assert(live_bytes == 0);
  assert(SKIP_Obstack_allocated_bytes() == 0);
}

static void check_copy_edge_cases(void) {
  sk_saved_obstack_t* outer = SKIP_new_Obstack();
  Node* sentinel = alloc_node(NULL, NULL, 123);

  // NULL obj, zero pages, or NULL pages must short-circuit without deref.
  size_t bytes_before = live_bytes;
  assert(SKIP_copy_with_pages(NULL, 0, NULL) == NULL);
  assert(SKIP_copy_with_pages(NULL, 4, NULL) == NULL);
  assert(SKIP_copy_with_pages(sentinel, 0, NULL) == sentinel);
  assert(SKIP_copy_with_pages(sentinel, 4, NULL) == sentinel);
  assert(live_bytes == bytes_before);

  // Empty array (len == 0 with refsHintMask == 1), zero-field class
  // (m_userByteSize == 0), and tightly packed short strings ("", "a",
  // "1234567") shared across aliases on a small page without spare words.
  static SKIP_gc_type_t empty_cls_type = {
      .m_refsHintMask = 1,
      .m_kind = kSkipGcKindClass,
      .m_userByteSize = 0,
  };
  static void* empty_cls_vtable[2] = {NULL, &empty_cls_type};

  sk_saved_obstack_t* region = SKIP_new_Obstack();
  void** empty_arr = alloc_ptr_array(0);
  char* empty_cls_storage = SKIP_Obstack_alloc(sizeof(void*));
  *(void***)empty_cls_storage = empty_cls_vtable;
  void* empty_cls = empty_cls_storage + sizeof(void*);
  char* s0 = alloc_string("", 0);
  char* s1 = alloc_string("a", 1);
  char* s7 = alloc_string("1234567", 7);
  Node* neighbor = alloc_node(s0, s7, 555);
  void** root = alloc_ptr_array(9);
  root[0] = empty_arr;
  root[1] = empty_cls;
  root[2] = s0;
  root[3] = s0;
  root[4] = s1;
  root[5] = s1;
  root[6] = s7;
  root[7] = s7;
  root[8] = neighbor;

  void** copied = (void**)SKIP_destroy_Obstack_with_value(region, root);
  assert(copied != root);
  assert(copied[0] != empty_arr && skip_array_len((char*)copied[0]) == 0);
  assert(copied[1] != empty_cls);
  assert(copied[2] == copied[3] && get_sk_string((char*)copied[2])->size == 0 &&
         ((char*)copied[2])[0] == '\0');
  assert(copied[4] == copied[5] && get_sk_string((char*)copied[4])->size == 1 &&
         memcmp(copied[4], "a", 2) == 0);
  assert(copied[6] == copied[7] && get_sk_string((char*)copied[6])->size == 7 &&
         memcmp(copied[6], "1234567", 8) == 0);
  Node* c_neighbor = (Node*)copied[8];
  assert(c_neighbor->left == copied[2] && c_neighbor->right == copied[6] &&
         c_neighbor->value == 555);

  // Single-large-page copy (pages[0] is the sole page, self-referential).
  sk_saved_obstack_t* lg_region = SKIP_new_Obstack();
  size_t large_len = (PAGE_SIZE / sizeof(void*)) + 32;
  void** sole_large = alloc_ptr_array(large_len);
  sole_large[0] = sole_large;
  sole_large[1] = sole_large;
  sole_large[2] = sentinel;
  void** adopted =
      (void**)SKIP_destroy_Obstack_with_value(lg_region, sole_large);
  assert(adopted == sole_large);
  assert(adopted[0] == sole_large && adopted[1] == sole_large &&
         adopted[2] == sentinel);
  assert(container_of((char*)adopted, sk_class_inst_t, data)->vtable ==
         array_vtable);

  SKIP_destroy_Obstack(outer);
  SKIP_Obstack_trim_pool();
  assert(live_bytes == 0);
  assert(SKIP_Obstack_allocated_bytes() == 0);
}

int main(void) {
  node_type.type.m_userByteSize = sizeof(Node);
  node_type.type.m_refsHintMask = 1;
  node_type.type.m_kind = kSkipGcKindClass;
  node_type.mask = 3;

  array_type.type.m_userByteSize = sizeof(void*);
  array_type.type.m_refsHintMask = 1;
  array_type.type.m_kind = kSkipGcKindArray;
  array_type.mask = 1;

  wide_type.type.m_userByteSize = WIDE_WORDS * sizeof(void*);
  wide_type.type.m_refsHintMask = 1;
  wide_type.type.m_kind = kSkipGcKindClass;
  wide_type.masks[0] = UINT64_C(1) | (UINT64_C(1) << 31) | (UINT64_C(1) << 32) |
                       (UINT64_C(1) << 63);
  wide_type.masks[1] = UINT64_C(1) | (UINT64_C(1) << 6);

  check_small_alloc_no_spare_word();
  check_get_obstack_idx();
  check_multipage_copy_and_large_page_cache_invalidation();
  check_copy_edge_cases();
  puts("obstack copy: OK");
  return 0;
}
