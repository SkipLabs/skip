/*
 * Portable scalar implementation of BLAKE3 (128-bit output = first 16 bytes
 * of the standard BLAKE3 digest), implemented from the official BLAKE3 v1.0
 * specification (https://github.com/BLAKE3-team/BLAKE3-specs, CC0-1.0).
 * Zero libc dependencies so the same code compiles cleanly for native SKIP64
 * and freestanding Wasm32 SKIP32, producing bit-for-bit identical digests.
 */

#include "runtime.h"

#define BLAKE3_BLOCK_LEN 64
#define BLAKE3_CHUNK_LEN 1024
#define BLAKE3_MAX_DEPTH 54

#define BLAKE3_FLAG_CHUNK_START (1u << 0)
#define BLAKE3_FLAG_CHUNK_END (1u << 1)
#define BLAKE3_FLAG_PARENT (1u << 2)
#define BLAKE3_FLAG_ROOT (1u << 3)

static const uint32_t blake3_iv[8] = {
    0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
    0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u,
};

static const uint8_t blake3_msg_perm[16] = {
    2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8,
};

static inline uint32_t blake3_rotr32(uint32_t x, unsigned int n) {
  return (x >> n) | (x << (32 - n));
}

static inline uint32_t blake3_load32le(const uint8_t* p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline void blake3_store32le(uint8_t* dst, uint32_t v) {
  memcpy(dst, &v, sizeof(v));
}

static inline uint64_t blake3_load64be(const uint8_t* p) {
  uint64_t v;
  memcpy(&v, p, sizeof(v));
  return __builtin_bswap64(v);
}

static inline void blake3_store64be(uint8_t* dst, uint64_t v) {
  uint64_t be = __builtin_bswap64(v);
  memcpy(dst, &be, sizeof(be));
}

static inline void blake3_g(uint32_t state[16], size_t a, size_t b, size_t c,
                            size_t d, uint32_t mx, uint32_t my) {
  state[a] = state[a] + state[b] + mx;
  state[d] = blake3_rotr32(state[d] ^ state[a], 16);
  state[c] = state[c] + state[d];
  state[b] = blake3_rotr32(state[b] ^ state[c], 12);
  state[a] = state[a] + state[b] + my;
  state[d] = blake3_rotr32(state[d] ^ state[a], 8);
  state[c] = state[c] + state[d];
  state[b] = blake3_rotr32(state[b] ^ state[c], 7);
}

static inline void blake3_round(uint32_t state[16], const uint32_t m[16]) {
  // Columns
  blake3_g(state, 0, 4, 8, 12, m[0], m[1]);
  blake3_g(state, 1, 5, 9, 13, m[2], m[3]);
  blake3_g(state, 2, 6, 10, 14, m[4], m[5]);
  blake3_g(state, 3, 7, 11, 15, m[6], m[7]);
  // Diagonals
  blake3_g(state, 0, 5, 10, 15, m[8], m[9]);
  blake3_g(state, 1, 6, 11, 12, m[10], m[11]);
  blake3_g(state, 2, 7, 8, 13, m[12], m[13]);
  blake3_g(state, 3, 4, 9, 14, m[14], m[15]);
}

static inline void blake3_permute(uint32_t m[16]) {
  uint32_t permuted[16];
  for (size_t i = 0; i < 16; i++) {
    permuted[i] = m[blake3_msg_perm[i]];
  }
  memcpy(m, permuted, sizeof(permuted));
}

static void blake3_compress(const uint32_t cv[8],
                            const uint8_t block[BLAKE3_BLOCK_LEN],
                            uint32_t block_len, uint64_t counter,
                            uint32_t flags, uint32_t out[16]) {
  uint32_t m[16];
  for (size_t i = 0; i < 16; i++) {
    m[i] = blake3_load32le(block + 4 * i);
  }

  uint32_t state[16] = {
      cv[0],
      cv[1],
      cv[2],
      cv[3],
      cv[4],
      cv[5],
      cv[6],
      cv[7],
      blake3_iv[0],
      blake3_iv[1],
      blake3_iv[2],
      blake3_iv[3],
      (uint32_t)counter,
      (uint32_t)(counter >> 32),
      block_len,
      flags,
  };

  blake3_round(state, m);
  blake3_permute(m);
  blake3_round(state, m);
  blake3_permute(m);
  blake3_round(state, m);
  blake3_permute(m);
  blake3_round(state, m);
  blake3_permute(m);
  blake3_round(state, m);
  blake3_permute(m);
  blake3_round(state, m);
  blake3_permute(m);
  blake3_round(state, m);

  for (size_t i = 0; i < 8; i++) {
    state[i] ^= state[i + 8];
    state[i + 8] ^= cv[i];
  }
  memcpy(out, state, sizeof(state));
}

typedef struct {
  uint32_t input_cv[8];
  uint8_t block[BLAKE3_BLOCK_LEN];
  uint32_t block_len;
  uint64_t counter;
  uint32_t flags;
} blake3_output_t;

static inline void blake3_output_cv(const blake3_output_t* out,
                                    uint32_t cv[8]) {
  uint32_t words[16];
  blake3_compress(out->input_cv, out->block, out->block_len, out->counter,
                  out->flags, words);
  memcpy(cv, words, 8 * sizeof(uint32_t));
}

static inline blake3_output_t blake3_parent_output(const uint32_t left_cv[8],
                                                   const uint32_t right_cv[8]) {
  blake3_output_t out;
  memcpy(out.input_cv, blake3_iv, sizeof(blake3_iv));
  for (size_t i = 0; i < 8; i++) {
    blake3_store32le(out.block + 4 * i, left_cv[i]);
    blake3_store32le(out.block + 32 + 4 * i, right_cv[i]);
  }
  out.block_len = BLAKE3_BLOCK_LEN;
  out.counter = 0;
  out.flags = BLAKE3_FLAG_PARENT;
  return out;
}

static blake3_output_t blake3_chunk_output(const uint8_t* chunk,
                                           size_t chunk_len,
                                           uint64_t chunk_counter) {
  uint32_t cv[8];
  memcpy(cv, blake3_iv, sizeof(blake3_iv));

  size_t offset = 0;
  uint32_t blocks_compressed = 0;
  while (chunk_len - offset > BLAKE3_BLOCK_LEN) {
    uint32_t flags = blocks_compressed == 0 ? BLAKE3_FLAG_CHUNK_START : 0u;
    uint32_t words[16];
    blake3_compress(cv, chunk + offset, BLAKE3_BLOCK_LEN, chunk_counter, flags,
                    words);
    memcpy(cv, words, 8 * sizeof(uint32_t));
    offset += BLAKE3_BLOCK_LEN;
    blocks_compressed++;
  }

  blake3_output_t out;
  memcpy(out.input_cv, cv, sizeof(cv));
  memset(out.block, 0, BLAKE3_BLOCK_LEN);
  size_t rem = chunk_len - offset;
  if (rem > 0) {
    memcpy(out.block, chunk + offset, rem);
  }
  out.block_len = (uint32_t)rem;
  out.counter = chunk_counter;
  out.flags = BLAKE3_FLAG_CHUNK_END |
              (blocks_compressed == 0 ? BLAKE3_FLAG_CHUNK_START : 0u);
  return out;
}

static void sk_blake3_128_bytes(const uint8_t* input, size_t len,
                                uint8_t out16[16]) {
  uint32_t cv_stack[BLAKE3_MAX_DEPTH][8];
  size_t stack_len = 0;
  uint64_t chunk_counter = 0;

  // Compress all full chunks except the final one (which may be <= 1024 bytes).
  while (len > BLAKE3_CHUNK_LEN) {
    blake3_output_t chunk_out =
        blake3_chunk_output(input, BLAKE3_CHUNK_LEN, chunk_counter);
    uint32_t new_cv[8];
    blake3_output_cv(&chunk_out, new_cv);

    uint64_t total_chunks = chunk_counter + 1;
    while ((total_chunks & 1u) == 0u) {
      blake3_output_t parent =
          blake3_parent_output(cv_stack[stack_len - 1], new_cv);
      stack_len--;
      blake3_output_cv(&parent, new_cv);
      total_chunks >>= 1;
    }
    memcpy(cv_stack[stack_len], new_cv, sizeof(new_cv));
    stack_len++;

    input += BLAKE3_CHUNK_LEN;
    len -= BLAKE3_CHUNK_LEN;
    chunk_counter++;
  }

  // Final chunk (0..1024 bytes).
  blake3_output_t root = blake3_chunk_output(input, len, chunk_counter);
  while (stack_len > 0) {
    uint32_t right_cv[8];
    blake3_output_cv(&root, right_cv);
    root = blake3_parent_output(cv_stack[stack_len - 1], right_cv);
    stack_len--;
  }

  uint32_t words[16];
  blake3_compress(root.input_cv, root.block, root.block_len, 0,
                  root.flags | BLAKE3_FLAG_ROOT, words);
  for (size_t i = 0; i < 4; i++) {
    blake3_store32le(out16 + 4 * i, words[i]);
  }
}

// Pack the first 16 BLAKE3 output bytes in big-endian order so that
// UInt128::toStringHex() prints the exact standard 32-char BLAKE3 hex prefix.
static inline SkipUInt128 blake3_pack_u128(const uint8_t out16[16]) {
  uint64_t hi = blake3_load64be(out16);
  uint64_t lo = blake3_load64be(out16 + 8);
  return ((SkipUInt128)hi << 64) | (SkipUInt128)lo;
}

SkipUInt128 SKIP_blake3_128_string(char* obj) {
  sk_string_t* str = get_sk_string(obj);
  uint8_t out16[16];
  sk_blake3_128_bytes((const uint8_t*)obj, (size_t)str->size, out16);
  return blake3_pack_u128(out16);
}

SkipUInt128 SKIP_blake3_128_combine(SkipInt a_lo, SkipInt a_hi, SkipInt b_lo,
                                    SkipInt b_hi) {
  uint8_t buf[32];
  blake3_store64be(buf, (uint64_t)a_hi);
  blake3_store64be(buf + 8, (uint64_t)a_lo);
  blake3_store64be(buf + 16, (uint64_t)b_hi);
  blake3_store64be(buf + 24, (uint64_t)b_lo);
  uint8_t out16[16];
  sk_blake3_128_bytes(buf, sizeof(buf), out16);
  return blake3_pack_u128(out16);
}

void sk_blake3_stream_init(sk_blake3_stream_t* s) {
  s->stack_len = 0;
  s->chunk_counter = 0;
  s->chunk_len = 0;
}

static void sk_blake3_stream_push_chunk(sk_blake3_stream_t* s) {
  blake3_output_t chunk_out =
      blake3_chunk_output(s->chunk_buf, BLAKE3_CHUNK_LEN, s->chunk_counter);
  uint32_t new_cv[8];
  blake3_output_cv(&chunk_out, new_cv);

  uint64_t total_chunks = s->chunk_counter + 1;
  while ((total_chunks & 1u) == 0u) {
    blake3_output_t parent =
        blake3_parent_output(s->cv_stack[s->stack_len - 1], new_cv);
    s->stack_len--;
    blake3_output_cv(&parent, new_cv);
    total_chunks >>= 1;
  }
  memcpy(s->cv_stack[s->stack_len], new_cv, sizeof(new_cv));
  s->stack_len++;
  s->chunk_counter++;
  s->chunk_len = 0;
}

void sk_blake3_stream_update(sk_blake3_stream_t* s, const void* data,
                             size_t len) {
  const uint8_t* p = (const uint8_t*)data;
  while (len > 0) {
    if (s->chunk_len == BLAKE3_CHUNK_LEN) {
      sk_blake3_stream_push_chunk(s);
    }
    size_t take = BLAKE3_CHUNK_LEN - s->chunk_len;
    if (take > len) take = len;
    memcpy(s->chunk_buf + s->chunk_len, p, take);
    s->chunk_len += take;
    p += take;
    len -= take;
  }
}

void sk_blake3_stream_finalize256(const sk_blake3_stream_t* s,
                                  uint8_t out32[32]) {
  blake3_output_t root =
      blake3_chunk_output(s->chunk_buf, s->chunk_len, s->chunk_counter);
  size_t stack_len = s->stack_len;
  while (stack_len > 0) {
    uint32_t right_cv[8];
    blake3_output_cv(&root, right_cv);
    root = blake3_parent_output(s->cv_stack[stack_len - 1], right_cv);
    stack_len--;
  }
  uint32_t words[16];
  blake3_compress(root.input_cv, root.block, root.block_len, 0,
                  root.flags | BLAKE3_FLAG_ROOT, words);
  for (size_t i = 0; i < 8; i++) {
    blake3_store32le(out32 + 4 * i, words[i]);
  }
}
