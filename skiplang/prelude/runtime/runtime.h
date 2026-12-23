/*****************************************************************************/
/* We are really trying to keep it to a bare minimum when it comes to C/C++
 * dependencies. We need the runtime to compile to webassembly, and each
 * additional dependency makes it more challenging.
 */
/*****************************************************************************/

#ifndef SKIP_RUNTIME
#define SKIP_RUNTIME 1

#include <stddef.h>
#include <stdint.h>

#ifndef PAGE_SIZE
#define PAGE_SIZE (1024 * 1024 * 8)
#endif

#define STACK_INIT_CAPACITY (1024)

typedef uint64_t SkipInt;
__extension__ typedef unsigned __int128 SkipUInt128;

#ifdef SKIP32
#ifndef WASM_HEAP_SIZE
#define WASM_HEAP_SIZE 1073741824
#endif

#define PERSISTENT_PAGE_BIT_SIZE 20
#define PERSISTENT_PAGE_SIZE (1 << PERSISTENT_PAGE_BIT_SIZE)
// Cover the full 4 GiB Wasm32 address space so `sk_dirty_pages` and
// `sk_dirty_pages_stack` never overflow after `memory.grow` past 1 GiB.
#define PERSISTENT_TABLE_SIZE (1U << (32 - PERSISTENT_PAGE_BIT_SIZE))
#endif

#ifdef SKIP64
#include <stdio.h>
#endif

#ifdef CTX_TABLE
#define CTX_TABLE_CAPACITY 256
void sk_clean_ctx_table(void);
void sk_remove_ctx(char* context);
void sk_print_ctx_table(void);
#endif

/*****************************************************************************/
/* Handy macros. */
/*****************************************************************************/

#define ptr_is_a_type_member_array(ptr, type, member) \
  (1 ? (ptr) : &((type*)0)->member[0])
#define container_of(ptr, type, member)                           \
  ((type*)((char*)ptr_is_a_type_member_array(ptr, type, member) - \
           offsetof(type, member)))

/* Sentinel pointer window [-SK_SENTINEL_BOUND, SK_SENTINEL_BOUND - 1],
 * matching `ReactiveTypes.kMinSentinelPtr` (-64) in backend/Types.sk. */
#define SK_SENTINEL_BOUND 64

/* Tagged immediate integer objects (@tagged_int) carry bit 0 = 1 in their
 * pointer word on 64-bit native targets. Heap/static object pointers are
 * aligned (>= 8 bytes) and FastOption.SentinelOption sentinels are even
 * (0, -2, -4, ... >= -64), so bit 0 unambiguously identifies a tagged
 * immediate. Tagging is disabled on 32-bit targets (Wasm32). */
static inline int sk_is_tagged_int(const void* ptr) {
#ifdef SKIP64
  return (((uintptr_t)ptr) & (uintptr_t)1) != 0;
#else
  (void)ptr;
  return 0;
#endif
}

/*****************************************************************************/
/* The error code thrown by the runtime. */
/*****************************************************************************/

#define ERROR_TODO 1
#define ERROR_EXEC 4
#define ERROR_CHANGING_CONST 22
#define ERROR_INVALID_EXTERNAL_POINTER 23
#define ERROR_OUT_OF_MEMORY 24
#define ERROR_INTERNAL_LOCK 25
#define ERROR_LOCAL_CONTEXT_NULL 26
#define ERROR_CONTEXT_NOT_INITIALIZED 27
#define ERROR_SYNC_SAME_CONTEXT 28
#define ERROR_NOT_IMPLEMENTED 29
#define ERROR_FLOAT_TOO_LARGE 30
#define ERROR_INVALID_STRING 31
#define ERROR_MAPPING_EXISTS 40
#define ERROR_MAPPING_FAILED 41
#define ERROR_MAPPING_MEMORY 42
#define ERROR_MAPPING_VERSION 43
#define ERROR_LOCKING 44
#define ERROR_FILE_IO 45
#define ERROR_MAPPING_SCHEMA_MISMATCH 46
#define ERROR_MEMORY_CHECK 88
#define ERROR_CONTEXT_CHECK 102
#define ERROR_ARG_PARSE 103

/*****************************************************************************/
/* Types used for the Obstack pages. */
/*****************************************************************************/

typedef struct sk_obstack sk_obstack_t;

/*****************************************************************************/
/* Types used for the hashtable. */
/*****************************************************************************/

#define TOMB ((uint64_t)-1)

typedef struct {
  sk_obstack_t* key;
  uint64_t value;
  sk_obstack_t* next;
} sk_cell_t;

typedef struct {
  size_t size;
  size_t rsize;
  size_t bitcapacity;
  sk_cell_t* data;
} sk_htbl_t;

void sk_htbl_init(sk_htbl_t* table, size_t bitcapacity);
void sk_htbl_free(sk_htbl_t* table);
void sk_htbl_add(sk_htbl_t* table, void* key, uint64_t value);
sk_cell_t* sk_htbl_find(sk_htbl_t* table, void* key);
int sk_htbl_mem(sk_htbl_t* table, void* key);
void sk_htbl_remove(sk_htbl_t* table, void* key);
SkipInt SKIP_String_cmp(unsigned char* str1, unsigned char* str2);
SkipInt SKIP_xxhash64_string(char* obj, SkipInt seed);
SkipUInt128 SKIP_xxh3_128_string(char* obj, SkipInt seed);
SkipUInt128 SKIP_xxh3_128_combine(SkipInt a_lo, SkipInt a_hi, SkipInt b_lo,
                                  SkipInt b_hi);
SkipUInt128 SKIP_blake3_128_string(char* obj);
SkipUInt128 SKIP_blake3_128_combine(SkipInt a_lo, SkipInt a_hi, SkipInt b_lo,
                                    SkipInt b_hi);

typedef struct {
  uint32_t cv_stack[54][8];
  size_t stack_len;
  uint64_t chunk_counter;
  uint8_t chunk_buf[1024];
  size_t chunk_len;
} sk_blake3_stream_t;

void sk_blake3_stream_init(sk_blake3_stream_t* s);
void sk_blake3_stream_update(sk_blake3_stream_t* s, const void* data,
                             size_t len);
void sk_blake3_stream_finalize256(const sk_blake3_stream_t* s,
                                  uint8_t out32[32]);

char* SKIP_canonical_blake3(char* obj);
SkipInt SKIP_estimate_bytes(char* obj);
SkipInt SKIP_get_persistent_live_bytes(void);
SkipInt SKIP_get_persistent_mapped_bytes(void);
SkipInt SKIP_get_persistent_punched_bytes(void);
void SKIP_palloc_register_pinned_types(void* mutex_sample, void* cond_sample);
SkipInt SKIP_palloc_compact_if_needed(double threshold);
SkipInt SKIP_palloc_compact_if_needed_sync(double threshold, uint32_t sync);
double SKIP_Float_fromBits(int64_t bits);
SkipUInt128 SKIP_hash128(void* obj);
size_t sk_get_nbr_pages(sk_obstack_t* from_page, sk_obstack_t* to_page);
sk_cell_t* sk_get_pages(sk_obstack_t* from_page, size_t size);
size_t sk_get_obstack_idx(char* ptr, sk_cell_t* pages, size_t size);

/*****************************************************************************/
/* Stack types. */
/*****************************************************************************/

typedef struct {
  void** value;
  void** slot;
} sk_value_t;

typedef struct {
  size_t head;
  size_t capacity : sizeof(size_t) * 8 - 1;
  size_t is_inline : 1;
  sk_value_t* values;
} sk_stack_t;

_Static_assert(sizeof(sk_stack_t) == 3 * sizeof(size_t),
               "sk_stack_t should stay 3 words");

void sk_stack_init(sk_stack_t* st, size_t capacity);
void sk_stack_init_inline(sk_stack_t* st, sk_value_t* buf, size_t capacity);
void sk_stack_free(sk_stack_t* st);
void sk_stack_push(sk_stack_t* st, void** value, void** slot);
sk_value_t sk_stack_pop(sk_stack_t* st);

/*****************************************************************************/
/* Stack3 types. */
/*****************************************************************************/

typedef struct {
  void* value1;
  void* value2;
  void* value3;
} sk_value3_t;

typedef struct {
  size_t head;
  size_t capacity;
  sk_value3_t* values;
} sk_stack3_t;

void sk_stack3_init(sk_stack3_t* st, size_t capacity);
void sk_stack3_free(sk_stack3_t* st);
void sk_stack3_push(sk_stack3_t* st, void* value1, void* value2, void* value3);
sk_value3_t sk_stack3_pop(sk_stack3_t* st);

/*****************************************************************************/
/* The type information exposed by the Skip compiler for each object. */
/*****************************************************************************/

#define kSkipGcKindClass 0
#define kSkipGcKindArray 1

// vtable entries created by createGCType in vtable.sk
typedef struct {
  uint8_t m_refsHintMask;
  uint8_t m_kind;  // either kSkipGcKindClass or kSkipGcKindArray
  uint8_t m_unused_tilesPerMask;
  uint8_t m_hasName;
  uint16_t m_uninternedMetadataByteSize;
  uint16_t m_unused_internedMetadataByteSize;
  SkipInt m_userByteSize;
  // Nominal type identity assigned by createVTableBuilders in vtable.sk
  // (1-based; 0 only for synthetic test structs).
  SkipInt m_typeIdentity;
  SkipInt m_refMask[0];
  // a 0-terminated name follows if m_hasName is true
} SKIP_gc_type_t;

/* The uninterned_metadata_byte_size is the size preceding the pointer to a
   non-string GC value. It is:
   - 1 word for kSkipGcKindClass, its vtable pointer (see sk_class_inst_t)
   - 2 words for kSkipGcKindArray, its vtable pointer preceded by its size on
       32 bits, itself preceded by an unused padding of 32 bits on 64-bits arch
       (see sk_array_t).
*/
#define uninterned_metadata_byte_size(ty)       \
  (ty_is_array(ty) ? offsetof(sk_array_t, data) \
                   : offsetof(sk_class_inst_t, data))
#define uninterned_metadata_word_size(ty) \
  (uninterned_metadata_byte_size(ty) / sizeof(void*))

#define ty_is_array(ty) ((ty)->m_kind == kSkipGcKindArray)

#define ty_is_array(ty) ((ty)->m_kind == kSkipGcKindArray)

SKIP_gc_type_t* get_gc_type(char* skip_object);

/*****************************************************************************/
/* Runtime & persisted type catalog (cross-binary state.db hot reload). */
/*****************************************************************************/

#define SK_TYPE_FLAG_ARRAY (1u << 0)
#define SK_TYPE_FLAG_CLOSURE (1u << 1)
#define SK_TYPE_FLAG_SINGLETON (1u << 2)
#define SK_TYPE_FLAG_EXTERNAL_PTR (1u << 3)
#define SK_TYPE_FLAG_PINNED (1u << 4)
#define SK_TYPE_FLAG_HAS_REFS (1u << 5)
#define SK_TYPE_FLAG_STORAGE_INVARIANT (1u << 6)
#define SK_TYPE_FLAG_REPLACEABLE (1u << 7)

// Flags stored in sk_persisted_type_desc_t.reserved.
#define SK_PERSISTED_FLAG_RETIRED (1u << 0)

// Read-only catalog entry emitted by the compiler per reachable concrete class.
typedef struct {
  uint64_t class_hash;
  uint64_t layout_hash;
  uint64_t transitive_code_hash;
  void* vtable_addr;
  void* singleton_addr;
  uint32_t flags;
  uint32_t vtable_slots;  // virtual method slots following the 4-word header
} sk_runtime_type_desc_t;

// Persisted append-only registry entry stored in state.db.blobs alongside
// copied SKIP_gc_type_t blobs in immutable 64 KiB extents. Each entry owns an
// immutable byte range [arena_offset, arena_offset + slot_capacity) inside
// VTABLE_ARENA_ADDR; each process populates its private MAP_PRIVATE
// VTABLE_ARENA_ADDR with its own binary's vtable (or a sentinel vtable backed
// by saved_gctype).
typedef struct {
  uint64_t class_hash;
  uint64_t layout_hash;
  uint64_t transitive_code_hash;
  const SKIP_gc_type_t* saved_gctype;
  void* canonical_singleton;
  uint32_t arena_offset;
  uint32_t slot_capacity;
  uint32_t flags;
  uint32_t gctype_size;
  uint32_t reserved;
  uint32_t writer_build_hash;
} sk_persisted_type_desc_t;

// Name-keyed persistent constant entry (stored in state.db's open-addressed
// const_tab with a 128-bit key so independent or upgraded binaries never
// collide on positional pconsts indices or 64-bit hash collisions).
typedef struct {
  uint64_t name_hash_lo;
  uint64_t name_hash_hi;
  void* value;
  uint32_t writer_build_hash;
  uint32_t pad;
} sk_const_entry_t;

void SKIP_register_type_catalog(const sk_runtime_type_desc_t* entries,
                                size_t count);
uint32_t sk_get_persisted_type_count(void);
// Returns the persisted type registry array. Callers in multi-process contexts
// must hold sk_global_lock() while dereferencing the returned pointer.
const sk_persisted_type_desc_t* sk_get_persisted_type_entries(void);
const SKIP_gc_type_t* sk_get_persisted_type_gctype(
    const sk_persisted_type_desc_t* desc);
int sk_vtable_arena_active(void);
void** sk_vtable_to_arena(void** vtable);
int sk_is_vtable_arena_ptr(const void* ptr);
int sk_singleton_lookup(void* rodata_obj, void** out_canon, uint32_t* out_idx);
void sk_singleton_store(uint32_t idx, void* canon);
#ifdef SKIP64
int sk_palloc_closures_code_equal(const SKIP_gc_type_t* ty1,
                                  const SKIP_gc_type_t* ty2);
#endif
void sk_track_external_pointer_interned(void);
void sk_track_external_pointer_freed(void);
int sk_is_cross_binary_reload(void);
uint32_t sk_current_build_hash(void);
void sk_defer_shared_lock_downgrade(int enable);
void sk_finish_persistent_init(void);
void sk_abort_persistent_init(void);
void sk_invalidate_reload_journal(void);
int sk_has_exclusive_data_lock(void);
void sk_unlock_data_to_shared(void);
int sk_global_trylock(void);
void sk_set_pconsts_len(size_t len);
size_t sk_get_pconsts_len(void);
void* sk_const_tab_lookup(uint64_t name_hash_lo, uint64_t name_hash_hi,
                          int* out_found);
void* sk_const_tab_lookup_with_writer(uint64_t name_hash_lo,
                                      uint64_t name_hash_hi, int* out_found,
                                      uint32_t* out_writer_hash);
void sk_const_tab_put(uint64_t name_hash_lo, uint64_t name_hash_hi,
                      void* value);
void* SKIP_intern_named_const(void* obj, uint64_t name_hash_lo,
                              uint64_t name_hash_hi);
void* SKIP_intern_named_const_slot(void* obj, void** slot,
                                   uint64_t name_hash_lo,
                                   uint64_t name_hash_hi);
char* sk_new_named_const(char* cst, uint64_t name_hash_lo,
                         uint64_t name_hash_hi);
char* sk_new_named_const_slot(char* cst, void** slot, uint64_t name_hash_lo,
                              uint64_t name_hash_hi);

/*****************************************************************************/
/* SKIP Class instance representation: */
/*****************************************************************************/

typedef struct {
  void** vtable;
  char data[0];
} sk_class_inst_t;

/*****************************************************************************/
/* SKIP Array representation: */
/*****************************************************************************/

typedef struct {
#ifdef SKIP64
  uint32_t unused_padding;
#endif
  uint32_t length;
  void** vtable;
  char data[0];
} sk_array_t;

#define skip_array_len(obj) (container_of(obj, sk_array_t, data)->length)

/*****************************************************************************/
/* SKIP objects: arrays and class instances. */
/*****************************************************************************/

#define skip_object_len(ty, obj) (ty_is_array(ty) ? skip_array_len(obj) : 1)

/*****************************************************************************/
/* SKIP String representation. */
/*****************************************************************************/

/*
 * Each skip object is preceded in memory by either a string header, if the
 * object is a string, or a vtable pointer otherwise. String headers are laid
 * out so that the least significant byte of the hash of a string is at the
 * same offset from the object pointer as the least significant byte of the
 * vtable pointer of a non-string object.  Vtable entries are guaranteed to
 * be 8-aligned, so their least significant 3 bits are clear. String hashes
 * are tagged so that bit 1 is always set. Therefore, strings can be
 * distinguished from other objects by reading what might be a vtable pointer
 * and testing bit 1.
 *
 * In 64-bit mode, reading the vtable pointer of obj reads 8 bytes from
 * obj-8, while in 32-bit mode it reads 4 bytes from obj-4. Labeling the
 * bytes 0x01 through 0x08, suppose memory is laid out as follows:
 *
 *                   SKIP64                 SKIP32
 * obj-8 -> ┌──────┐
 *          │ 0x01 │ ⎫       ⎫              ⎫
 * obj-7 -> ├──────┤ ⎪       ⎪              ⎪
 *          │ 0x02 │ ⎪       ⎪              ⎪
 * obj-6 -> ├──────┤ ⎬ hash  ⎪              ⎬ size
 *          │ 0x03 │ ⎪       ⎪              ⎪
 * obj-5 -> ├──────┤ ⎪       ⎪              ⎪
 *          │ 0x04 │ ⎭       ⎪              ⎭
 * obj-4 -> ├──────┤         ⎬ vtable ptr
 *          │ 0x05 │ ⎫       ⎪              ⎫       ⎫
 * obj-3 -> ├──────┤ ⎪       ⎪              ⎪       ⎪
 *          │ 0x06 │ ⎪       ⎪              ⎪       ⎪
 * obj-2 -> ├──────┤ ⎬ size  ⎪              ⎬ hash  ⎬ vtable ptr
 *          │ 0x07 │ ⎪       ⎪              ⎪       ⎪
 * obj-1 -> ├──────┤ ⎪       ⎪              ⎪       ⎪
 *          │ 0x08 │ ⎭       ⎭              ⎭       ⎭
 * obj   -> ├──────┤
 *          │      │
 *
 * On little-endian machines, the vtable pointer in 64-bit mode will be
 * 0x0807060504030201 and in 32-bit mode, 0x08070605. So the low byte in
 * 64-bit mode is that labeled 0x01 while in 32-bit mode the low byte is
 * 0x05. Therefore in 64-bit mode the string hash is stored in [obj-8,obj-5],
 * with the size in [obj-4,obj-1], while in 32-bit mode the order is
 * reversed: the hash in [obj-4,obj-1] and the size in [obj-8,obj-5].
 *
 * The compiler generates code that depends on this representation,
 * see AsmOutput::sk_string_header.
 *
 * Resolving this reliance on a little-endian architecture would
 * require treating the string header as a single 64-bit value in
 * 64-bit mode, but not in 32 bit mode. Additionally, the code emitted
 * by the compiler for pattern matching on string constants reads the
 * 64-bit string header with a single load, which in 32-bit mode,
 * would need to be changed to 2 32-bit loads, combining the results
 * using sk_string_header.
 */

typedef struct {
#ifdef SKIP64
  uint32_t hash;
  uint32_t size;
#else
  uint32_t size;
  uint32_t hash;
#endif
  char data[0];
} sk_string_t;

#define sk_string_header_size (offsetof(sk_string_t, data))
sk_string_t* get_sk_string(char* obj);

/*****************************************************************************/
/* SKIP linked list. */
/*****************************************************************************/

typedef struct {
  void* head;
  void* tail;
} sk_list_t;

/*****************************************************************************/
/* Function signatures. */
/*****************************************************************************/

typedef char* Context;
typedef char* Contexts;
typedef char* ContextsWithActions;
typedef char* Fork;

#ifndef __cplusplus
int(memcmp)(const void* ptr1, const void* ptr2, size_t num);
void*(memcpy)(void* restrict dst, const void* restrict src, size_t n);
void*(memset)(void* b, int c, size_t len);
#endif

char* SKIP_Obstack_alloc(size_t size);
char* SKIP_Obstack_alloc_slow(size_t size);
#ifdef SKIP64
extern __thread char* SKIP_obstack_head;
extern __thread char* SKIP_obstack_end;
void SKIP_Obstack_trim_pool(void);
#endif
uint32_t SKIP_String_byteSize(char* str);
void sk_obstack_unlink_page(sk_cell_t*, sk_cell_t*, size_t);
void* SKIP_copy_with_pages(void* obj, size_t nbr_pages, sk_cell_t* pages);
uint32_t SKIP_getArraySize(char*);
char* SKIP_get_free_slot(uint32_t);
void* SKIP_intern(void* obj);
void* SKIP_intern_const(void* obj, void** slot);
void SKIP_register_const_slot(void** slot);
void* SKIP_intern_shared(void* obj);
void SKIP_invalid_utf8(void);
SkipInt SKIP_isEq(char* obj1, char* obj2);
uint32_t SKIP_is_string(char* obj);
void SKIP_print_char(uint32_t);

void SKIP_throw(void*);
void SKIP_clearExn(void);
__attribute__((noreturn)) void SKIP_throw_cruntime(int32_t);

void sk_commit(Contexts, uint32_t);
Contexts SKIP_contexts_get_unsafe(void);
Contexts SKIP_contexts_get(void);
void sk_contexts_set(Contexts);
void sk_contexts_set_unsafe(Contexts);
uintptr_t sk_decr_ref_count(void*);
void sk_free_size(void*, size_t);
void sk_free_root(Contexts);
Context SKIP_get_fork_context(Contexts, Fork);
void SKIP_contexts_init_if_missing(Contexts obj);
void SKIP_unsafe_free_two(Contexts a, Contexts b);
Contexts sk_context_sync_commit(Contexts contexts, Contexts old_contexts,
                                Contexts resolved_contexts, uint32_t sync);
Contexts SKIP_context_commit_no_lock(Contexts old_contexts,
                                     Contexts resolved_contexts, uint32_t sync);
uint32_t SKIP_has_fork_context(Contexts, Fork);

void sk_global_lock(void);
void sk_global_unlock(void);
int sk_thread_holds_global_lock(void);
void sk_incr_ref_count(void*);
int sk_is_const(void*);
int sk_is_large_page(sk_obstack_t* page);
int sk_is_static(void*);
void* sk_malloc(size_t size);
char* sk_new_const(char* cst);
void sk_obstack_attach_page(sk_obstack_t* lpage, sk_obstack_t* next);
size_t sk_page_size(sk_obstack_t* page);
void* sk_palloc(size_t size);
void* sk_palloc_noscan(size_t size);
char* sk_intern_string_palloc(char* obj);
void sk_unintern_string(char* obj);
void sk_persist_consts(void);
void sk_pfree_size(void*, size_t);
void sk_print_int(SkipInt);
void sk_staging(void);
char* sk_string_alloc(uint32_t size);
void sk_string_set_hash(char* obj);
char* sk_string_create(const char* buffer, uint32_t size);
char* sk_string_create_pinned(const char* buffer, uint32_t size);
void sk_string_check_c_safe(char* str);
void throw_Invalid_utf8(void);
void todo(char* err, char* msg);
char* sk_get_external_pointer(void);
char* sk_get_external_pointer_destructor(char* obj);
uint32_t sk_get_external_pointer_value(char* obj);
uint32_t sk_get_magic_number(char* obj);
void sk_call_external_pointer_destructor(char*, uint32_t);
int sk_is_nofile_mode(void);
uint32_t SKIP_is_nofile_mode(void);
char* SKIP_persistent_heap_path(void);
void SKIP_open_persistent_heap(char* path_obj, uint32_t is_create,
                               int64_t capacity);
void SKIP_ensure_no_aslr(void);
int32_t SKIP_disable_runtime_cli_args(void);
extern sk_list_t* sk_external_pointers;
#ifdef SKIP64
extern char* sk_bootstrap_heap_start;
extern char* sk_bootstrap_heap_end;
extern char* sk_bootstrap_blobs_start;
extern char* sk_bootstrap_blobs_end;
typedef struct {
  void* src;
  void* dst;
} sk_ro_fwd_entry_t;
typedef struct {
  sk_ro_fwd_entry_t* entries;
  size_t cap;
  size_t len;
} sk_ro_fwd_t;
void* sk_intern_shared_with_ro_fwd(void* obj, sk_ro_fwd_t* ro_fwd_ext);
void sk_ro_fwd_free(sk_ro_fwd_t* m);
void sk_rebind_consts_for_persistent_heap(int is_create);
void sk_open_persistent_heap(const char* fileName, int is_create,
                             size_t icapacity);
#endif
void sk_check_has_lock(void);
void sk_free_obj(sk_stack_t* st, char* obj);
void sk_free_external_pointers(void);
uintptr_t sk_get_ref_count(void* obj);
void SKIP_throwInvalidSynchronization(void);
void SKIP_call_finalize(char*, char*);
void SKIP_exit(SkipInt);
void sk_heap_sort(sk_cell_t* arr, size_t n);

typedef struct sk_gc_frame {
  struct sk_gc_frame* prev;
  uint32_t count;
  uint32_t reserved;
  void* roots[];
} sk_gc_frame_t;

void SKIP_gc_push_frame(sk_gc_frame_t* frame, uint32_t count);
void SKIP_gc_pop_frame(sk_gc_frame_t* frame);
sk_gc_frame_t* SKIP_gc_get_frame(void);
void SKIP_gc_restore_frame(sk_gc_frame_t* frame);
void SKIP_gc_pin(void* obj);
void SKIP_gc_clear_pins(void);
void SKIP_gc_pin_all_push(void);
void SKIP_gc_pin_all_pop(void);
void SKIP_gc_set_exn_root(void* exn);
void SKIP_gc_enable(void);
uint32_t SKIP_gc_is_enabled(void);
void SKIP_gc_set_threshold(size_t bytes);
void SKIP_gc_collect(void);
void SKIP_gc_collect_minor(void);
void* SKIP_gc_region_enter(void);
void SKIP_gc_region_exit_void(void* token);
void* SKIP_gc_region_exit_ptr(void* token, void* root);
void SKIP_gc_region_exit_ptrs(void* token, void** roots, uint32_t count);
void SKIP_gc_region_unwind(void* token);
uint64_t SKIP_gc_collections(void);
uint64_t SKIP_gc_minor_collections(void);
uint64_t SKIP_gc_major_collections(void);
size_t SKIP_gc_live_bytes(void);
void SKIP_gc_write_barrier(void* owner, void* val);
void SKIP_gc_write_barrier_slow(void* owner, void* val);
char* SKIP_gc_alloc_scan(size_t size);
char* SKIP_gc_alloc_noscan(size_t size);
char* SKIP_gc_alloc_scan_slow(size_t alloc_sz);
char* SKIP_gc_alloc_noscan_slow(size_t alloc_sz);
void* SKIP_gc_calloc_scan(size_t size);
void* SKIP_gc_calloc_noscan(size_t size);
void* SKIP_gc_calloc_scan_slow(size_t alloc_sz);
void* SKIP_gc_calloc_noscan_slow(size_t alloc_sz);
void sk_obstack_set_gc_hook(char* (*hook)(size_t));
void sk_obstack_set_gc_mem_hooks(size_t (*bytes_fn)(void),
                                 void (*collect_fn)(void));
void sk_obstack_set_gc_region_hooks(void* (*push_fn)(void),
                                    int (*destroy_fn)(void*),
                                    int (*destroy_val_fn)(void*, void*, void**),
                                    int (*collect_val_fn)(void*, void*, void**),
                                    int (*is_token_fn)(void*));
int sk_obstack_gc_enabled(void);
void sk_copy_set_gc_wb_hook(void (*hook)(void*, void*));
void sk_copy_set_gc_frame_hooks(sk_gc_frame_t* (*get_fn)(void),
                                void (*push_fn)(sk_gc_frame_t*, uint32_t),
                                void (*pop_fn)(sk_gc_frame_t*));
void sk_runtime_set_gc_frame_hooks(void (*push_fn)(sk_gc_frame_t*, uint32_t),
                                   void (*pop_fn)(sk_gc_frame_t*));
void sk_runtime_gc_push_frame(sk_gc_frame_t* frame, uint32_t count);
void sk_runtime_gc_pop_frame(sk_gc_frame_t* frame);
void sk_copy_set_gc_pin_hooks(void (*push_fn)(void), void (*pop_fn)(void));
void sk_copy_set_on_move_hook(void (*hook)(void* old_obj, void* new_obj));
void sk_gc_set_trace_hooks(void (*on_move)(void* old_obj, void* new_obj),
                           void (*on_free_range)(const void* start,
                                                 const void* end),
                           void (*on_sweep_dead)(int (*is_live)(const void*)));
void sk_string_set_gc_pin_hooks(void (*push_fn)(void), void (*pop_fn)(void));
void sk_obstack_set_gc_pin_hooks(void (*push_fn)(void), void (*pop_fn)(void));
#ifdef SKIP32
void sk_memory_set_gc_oom_hook(void (*collect_hook)(void));
void sk_memory_release_persistent_quarantine(void);
#endif
void sk_intern_set_gc_owns_hook(int (*hook)(const void*));
int sk_gc_owns_ptr(const void* ptr);
void sk_intern_set_gc_oom_pause_hooks(void (*pause_fn)(void),
                                      void (*resume_fn)(void));
#ifdef SKIP32
void sk_intern_abort_cleanup(void);
#endif
#define SK_GC_MAX_ANCESTOR_HEAPS 8
const void* sk_gc_get_current_heap(void);
void sk_gc_set_parent_heap(const void* parent);
void sk_gc_set_ancestor_heaps(const void* const* heaps, int count);
int sk_gc_get_ancestor_heaps(const void** out, int max_count);
#ifdef SKIP64
void SKIP_gc_worker_enable(void);
void* SKIP_gc_worker_detach(void);
void* SKIP_gc_worker_transfer(void* detached, void* root);
int SKIP_gc_worker_should_adopt(const void* detached);
void SKIP_gc_worker_adopt(void* detached);
void SKIP_gc_worker_release(void* detached);
void* SKIP_gc_worker_save(void);
const void* SKIP_gc_worker_saved_heap(const void* saved);
void SKIP_gc_worker_restore(void* saved);
int sk_parallel_pool_is_started(void);
#endif

void SKIP_telemetry_configure(int64_t enabled, int64_t min_level, int64_t sink,
                              int64_t fd);
int64_t SKIP_telemetry_is_enabled(void);
int64_t SKIP_telemetry_log_enabled(int64_t level);
void SKIP_telemetry_set_tick(int64_t tick);
int64_t SKIP_telemetry_active_tick(void);
int64_t SKIP_telemetry_active_id(void);
int64_t SKIP_telemetry_dropped_count(void);
int64_t SKIP_telemetry_start(int64_t parent_id, int64_t dir_hi, int64_t dir_lo,
                             char* kind);
void SKIP_telemetry_end(int64_t id, int64_t prev_id, int64_t prev_dir_hi,
                        int64_t prev_dir_lo, int64_t recomputed,
                        int64_t changed);
void SKIP_telemetry_log(int64_t level, char* msg, char* file, int64_t line);
void SKIP_telemetry_crash(char* msg);
void SKIP_telemetry_dir_meta(int64_t dir_hi, int64_t dir_lo, char* alias,
                             char* desc);
void SKIP_telemetry_snapshot_lag(int64_t tick, int64_t min_active_tick);
void SKIP_telemetry_flush(void);
char* SKIP_telemetry_drain(void);
void SKIP_telemetry_worker_set_parent(int64_t parent_id, int64_t tick,
                                      int64_t dir_hi, int64_t dir_lo);
int64_t SKIP_telemetry_worker_take(void);
void SKIP_telemetry_worker_merge(int64_t handle);

int sk_fs_trace_is_active(void);
void sk_fs_trace_record(const char* path, int is_dir);
void sk_fs_trace_record_created(const char* path);
void sk_fs_trace_mark_overflow(void);
void SKIP_fs_trace_begin(void);
char* SKIP_fs_trace_end(void);

#ifdef SKIP32
int SKIP_get_version(void);
void sk_persistent_write(char* addr, size_t size);
#endif

#endif
