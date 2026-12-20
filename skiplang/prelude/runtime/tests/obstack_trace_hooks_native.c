// Pinning regression test for mistralai/skip#41 (obstack.c missing trace
// hooks): every sk_free_page call site must notify
// sk_obstack_on_free_page_hook — installed unconditionally at runtime init by
// stacktrace.cpp initHooks() as clearActiveTracesInRange — so the
// thread-local active stack-trace ring never keeps exception pointers into
// reclaimed (and possibly pool-reused) pages. Covers the three sites that
// bypassed the hook:
// 1. SKIP_collect_Obstack_with_value's dead-page pre-pass,
// 2. sk_compact_region's sparse-page evacuation frees,
// 3. SKIP_release_Obstack's detached-arena release (parallel_map workers),
// plus the already-notifying SKIP_destroy_Obstack rewind path as a control.
#define SKIP64 1
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "../copy.c"
#include "../obstack.c"
#include "../runtime.c"
#include "../stack.c"
#include "../string.c"

static size_t live_bytes;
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
  (void)code;
  abort();
}

typedef struct Node {
  struct Node* left;
  struct Node* right;
  size_t value;
} Node;

static struct {
  SKIP_gc_type_t type;
  SkipInt mask;
} node_type;
static void* node_vtable[2] = {NULL, &node_type};

static Node* node(Node* left, Node* right, size_t value) {
  char* storage = SKIP_Obstack_alloc(sizeof(void*) + sizeof(Node));
  *(void***)storage = node_vtable;
  Node* result = (Node*)(storage + sizeof(void*));
  *result = (Node){left, right, value};
  return result;
}

/* Free-page hook recorder. */
enum { MAX_RECORDED = 64 };
static size_t g_hook_calls;
static const void* g_hook_start[MAX_RECORDED];
static const void* g_hook_end[MAX_RECORDED];

static void record_free_page(const void* start, const void* end) {
  assert(g_hook_calls < MAX_RECORDED);
  g_hook_start[g_hook_calls] = start;
  g_hook_end[g_hook_calls] = end;
  g_hook_calls++;
}

static int hook_saw(const void* start, const void* end) {
  for (size_t i = 0; i < g_hook_calls; i++) {
    if (g_hook_start[i] == start && g_hook_end[i] == end) return 1;
  }
  return 0;
}

/* Snapshot the current page chain from `page` back to `stop` (exclusive). */
static size_t snapshot_pages(const void** starts, const void** ends, size_t cap,
                             sk_obstack_t* stop) {
  size_t n = 0;
  for (sk_obstack_t* cursor = page; cursor != NULL && cursor != stop;
       cursor = cursor->previous) {
    assert(n < cap);
    starts[n] = cursor;
    ends[n] = (const char*)cursor + cursor->size;
    n++;
  }
  return n;
}

static void check_collect_notifies_free_hook(void) {
  sk_saved_obstack_t* outer = SKIP_new_Obstack();
  Node* parent = node(NULL, NULL, 31);
  sk_saved_obstack_t* region = SKIP_new_Obstack();

  /* Sparse live chain interleaved with unreachable garbage, mirroring
     check_sparse_pages in region_checkpoint.c: every inner-region page is
     either fully dead (reclaimed by the collect pre-pass) or sparse (evacuated
     by sk_compact_region), so all of them must be hook-notified. */
  Node* root = parent;
  for (size_t i = 0; i < 10; i++) {
    memset(SKIP_Obstack_alloc(PAGE_SIZE / 2), 0x42, PAGE_SIZE / 2);
    root = node(root, parent, i);
  }

  const void* starts[MAX_RECORDED];
  const void* ends[MAX_RECORDED];
  size_t n_before = snapshot_pages(starts, ends, MAX_RECORDED, region->page);
  assert(n_before >= 3);

  g_hook_calls = 0;
  root = SKIP_collect_Obstack_with_value(region, root);
  assert(g_hook_calls == n_before);
  for (size_t i = 0; i < n_before; i++) {
    assert(hook_saw(starts[i], ends[i]));
  }

  /* The live chain survives compaction, forwarded to fresh pages; `parent`
     lives on the saved outer page and keeps its address. */
  for (size_t i = 10; i != 0; i--) {
    assert(root->value == i - 1 && root->right == parent);
    root = root->left;
  }
  assert(root == parent);

  SKIP_destroy_Obstack(region);
  SKIP_destroy_Obstack(outer);
  SKIP_Obstack_trim_pool();
  assert(live_bytes == 0);
}

static void check_release_notifies_free_hook(void) {
  /* Detached arenas (parallel_map workers) release their pages through
     SKIP_release_Obstack, which must notify the hook once per freed page. */
  assert(page == NULL && SKIP_obstack_head == NULL);
  for (size_t i = 0; i < 100; i++) (void)node(NULL, NULL, i);
  sk_new_page();
  for (size_t i = 0; i < 100; i++) (void)node(NULL, NULL, i);

  const void* starts[MAX_RECORDED];
  const void* ends[MAX_RECORDED];
  size_t n_before = snapshot_pages(starts, ends, MAX_RECORDED, NULL);
  assert(n_before == 2);

  void* arena = SKIP_detach_Obstack();
  assert(page == NULL && SKIP_obstack_head == NULL);

  g_hook_calls = 0;
  SKIP_release_Obstack(arena);
  assert(g_hook_calls == n_before);
  for (size_t i = 0; i < n_before; i++) {
    assert(hook_saw(starts[i], ends[i]));
  }

  SKIP_Obstack_trim_pool();
  assert(live_bytes == 0);
}

static void check_destroy_notifies_free_hook(void) {
  /* Control: the SKIP_destroy_Obstack rewind path already notified the hook
     before this fix; pin that behavior as well. */
  assert(page == NULL && SKIP_obstack_head == NULL);
  sk_saved_obstack_t* region = SKIP_new_Obstack();
  for (size_t i = 0; i < 100; i++) (void)node(NULL, NULL, i);

  const void* starts[MAX_RECORDED];
  const void* ends[MAX_RECORDED];
  size_t n_before = snapshot_pages(starts, ends, MAX_RECORDED, region->page);
  assert(n_before >= 1);

  g_hook_calls = 0;
  SKIP_destroy_Obstack(region);
  assert(g_hook_calls == n_before);
  for (size_t i = 0; i < n_before; i++) {
    assert(hook_saw(starts[i], ends[i]));
  }

  SKIP_Obstack_trim_pool();
  assert(live_bytes == 0);
}

int main(void) {
  node_type.type.m_userByteSize = sizeof(Node);
  node_type.type.m_refsHintMask = 1;
  node_type.type.m_kind = kSkipGcKindClass;
  node_type.mask = 3;

  sk_obstack_set_on_free_page_hook(record_free_page);

  puts("check_collect_notifies_free_hook");
  check_collect_notifies_free_hook();
  puts("check_release_notifies_free_hook");
  check_release_notifies_free_hook();
  puts("check_destroy_notifies_free_hook (control)");
  check_destroy_notifies_free_hook();
  puts("obstack trace hooks: OK");
  return 0;
}
