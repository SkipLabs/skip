#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/opensslv.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#if OPENSSL_VERSION_NUMBER < 0x30000000L
#error "sktls requires OpenSSL 3.0 or newer"
#endif

extern void sk_string_check_c_safe(char* str);

#ifdef MSG_NOSIGNAL
static int sktls_bio_read(BIO* b, char* out, int outl) {
  if (out == NULL || outl <= 0) return 0;
  int fd = -1;
  if (BIO_get_fd(b, &fd) < 0 || fd < 0) return -1;
  BIO_clear_retry_flags(b);
  errno = 0;
  ssize_t n = recv(fd, out, (size_t)outl, 0);
  if (n < 0) {
    if (errno == EINTR) {
      BIO_set_retry_read(b);
    }
    return -1;
  }
  if (n == 0) {
    BIO_set_flags(b, BIO_FLAGS_IN_EOF);
  }
  return (int)n;
}

static int sktls_bio_write(BIO* b, const char* in, int inl) {
  if (in == NULL || inl <= 0) return 0;
  int fd = -1;
  if (BIO_get_fd(b, &fd) < 0 || fd < 0) return -1;
  BIO_clear_retry_flags(b);
  errno = 0;
  ssize_t n = send(fd, in, (size_t)inl, MSG_NOSIGNAL);
  if (n < 0) {
    if (errno == EINTR) {
      BIO_set_retry_write(b);
    }
    return -1;
  }
  return (int)n;
}

static long sktls_bio_ctrl(BIO* b, int cmd, long num, void* ptr) {
  switch (cmd) {
    case BIO_C_SET_FD: {
      int fd = ptr != NULL ? *(int*)ptr : -1;
      BIO_clear_flags(b, BIO_FLAGS_IN_EOF);
      BIO_set_data(b, (void*)(intptr_t)fd);
      BIO_set_shutdown(b, (int)num);
      BIO_set_init(b, 1);
      return 1;
    }
    case BIO_C_GET_FD: {
      if (!BIO_get_init(b)) return -1;
      int fd = (int)(intptr_t)BIO_get_data(b);
      if (ptr != NULL) *(int*)ptr = fd;
      return (long)fd;
    }
    case BIO_CTRL_EOF:
      return (BIO_get_flags(b) & BIO_FLAGS_IN_EOF) != 0 ? 1 : 0;
    case BIO_CTRL_GET_CLOSE:
      return BIO_get_shutdown(b);
    case BIO_CTRL_SET_CLOSE:
      BIO_set_shutdown(b, (int)num);
      return 1;
    case BIO_CTRL_FLUSH:
    case BIO_CTRL_DUP:
      return 1;
    default:
      return 0;
  }
}

static int sktls_bio_new(BIO* b) {
  BIO_set_init(b, 0);
  BIO_set_data(b, (void*)(intptr_t)-1);
  BIO_set_shutdown(b, BIO_NOCLOSE);
  return 1;
}

static int sktls_bio_free(BIO* b) {
  if (b == NULL) return 0;
  if (BIO_get_shutdown(b) && BIO_get_init(b)) {
    int fd = (int)(intptr_t)BIO_get_data(b);
    if (fd >= 0) (void)close(fd);
    BIO_set_init(b, 0);
  }
  return 1;
}

static pthread_once_t g_sktls_bio_once = PTHREAD_ONCE_INIT;
static BIO_METHOD* g_sktls_bio_method = NULL;

static void init_sktls_bio_method(void) {
  int idx = BIO_get_new_index();
  if (idx < 0) return;
  BIO_METHOD* m = BIO_meth_new(idx | BIO_TYPE_SOURCE_SINK, "sktls_nosigpipe");
  if (m == NULL) return;
  BIO_meth_set_write(m, sktls_bio_write);
  BIO_meth_set_read(m, sktls_bio_read);
  BIO_meth_set_ctrl(m, sktls_bio_ctrl);
  BIO_meth_set_create(m, sktls_bio_new);
  BIO_meth_set_destroy(m, sktls_bio_free);
  g_sktls_bio_method = m;
}
#endif

static int sktls_attach_fd(SSL* ssl, int fd) {
#ifdef SO_NOSIGPIPE
  int one = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
#ifdef MSG_NOSIGNAL
  pthread_once(&g_sktls_bio_once, init_sktls_bio_method);
  if (g_sktls_bio_method == NULL) return 0;
  BIO* bio = BIO_new(g_sktls_bio_method);
  if (bio == NULL) return 0;
  if (BIO_set_fd(bio, fd, BIO_NOCLOSE) != 1) {
    BIO_free(bio);
    return 0;
  }
  SSL_set_bio(ssl, bio, bio);
  return 1;
#else
  return SSL_set_fd(ssl, fd) == 1;
#endif
}

static int configure_alpn_wire(const char* csv, unsigned char* out,
                               size_t out_cap) {
  size_t pos = 0;
  const char* p = csv;
  for (;;) {
    const char* comma = strchr(p, ',');
    size_t len = comma ? (size_t)(comma - p) : strlen(p);
    if (len == 0 || len > 255) {
      return -1;
    }
    if (pos + 1 + len > out_cap) {
      return -1;
    }
    out[pos++] = (unsigned char)len;
    memcpy(out + pos, p, len);
    pos += len;
    if (!comma) break;
    p = comma + 1;
  }
  return (int)pos;
}

typedef struct {
  unsigned char wire[256];
  unsigned int wire_len;
} sktls_alpn_t;

static pthread_once_t g_sktls_alpn_ex_once = PTHREAD_ONCE_INIT;
static int g_sktls_alpn_ex_idx = -1;

static void sktls_alpn_ex_free(void* parent, void* ptr, CRYPTO_EX_DATA* ad,
                               int idx, long argl, void* argp) {
  (void)parent;
  (void)ad;
  (void)idx;
  (void)argl;
  (void)argp;
  free(ptr);
}

static void init_sktls_alpn_ex_idx(void) {
  g_sktls_alpn_ex_idx =
      SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, sktls_alpn_ex_free);
}

static int server_alpn_select_cb(SSL* ssl, const unsigned char** out,
                                 unsigned char* outlen, const unsigned char* in,
                                 unsigned int inlen, void* arg) {
  (void)ssl;
  const sktls_alpn_t* alpn = (const sktls_alpn_t*)arg;
  if (alpn == NULL || alpn->wire_len == 0) {
    return SSL_TLSEXT_ERR_NOACK;
  }
  if (SSL_select_next_proto((unsigned char**)out, outlen, alpn->wire,
                            alpn->wire_len, in,
                            inlen) == OPENSSL_NPN_NEGOTIATED) {
    return SSL_TLSEXT_ERR_OK;
  }
  return SSL_TLSEXT_ERR_ALERT_FATAL;
}

typedef struct {
  SSL_CTX* ctx;
  int verify_peer;
} sktls_ctx_t;

void* SKIP_sktls_server_ctx_new(char* cert_path, char* key_path,
                                char* alpn_csv) {
  sk_string_check_c_safe(cert_path);
  sk_string_check_c_safe(key_path);
  sk_string_check_c_safe(alpn_csv);

  ERR_clear_error();
  sktls_ctx_t* w = (sktls_ctx_t*)calloc(1, sizeof(sktls_ctx_t));
  if (w == NULL) return NULL;

  w->ctx = SSL_CTX_new(TLS_server_method());
  if (w->ctx == NULL) {
    ERR_clear_error();
    free(w);
    return NULL;
  }
  if (SSL_CTX_set_min_proto_version(w->ctx, TLS1_2_VERSION) != 1) {
    ERR_clear_error();
    SSL_CTX_free(w->ctx);
    free(w);
    return NULL;
  }
  SSL_CTX_set_options(w->ctx, SSL_OP_NO_RENEGOTIATION);

  if (SSL_CTX_use_certificate_chain_file(w->ctx, cert_path) != 1 ||
      SSL_CTX_use_PrivateKey_file(w->ctx, key_path, SSL_FILETYPE_PEM) != 1 ||
      SSL_CTX_check_private_key(w->ctx) != 1) {
    ERR_clear_error();
    SSL_CTX_free(w->ctx);
    free(w);
    return NULL;
  }

  if (alpn_csv[0] != '\0') {
    pthread_once(&g_sktls_alpn_ex_once, init_sktls_alpn_ex_idx);
    sktls_alpn_t* alpn = (sktls_alpn_t*)calloc(1, sizeof(sktls_alpn_t));
    if (g_sktls_alpn_ex_idx < 0 || alpn == NULL) {
      free(alpn);
      ERR_clear_error();
      SSL_CTX_free(w->ctx);
      free(w);
      return NULL;
    }
    int n = configure_alpn_wire(alpn_csv, alpn->wire, sizeof(alpn->wire));
    if (n <= 0 || SSL_CTX_set_ex_data(w->ctx, g_sktls_alpn_ex_idx, alpn) != 1) {
      free(alpn);
      ERR_clear_error();
      SSL_CTX_free(w->ctx);
      free(w);
      return NULL;
    }
    alpn->wire_len = (unsigned int)n;
    SSL_CTX_set_alpn_select_cb(w->ctx, server_alpn_select_cb, alpn);
  }
  return w;
}

void* SKIP_sktls_client_ctx_new(char* ca_path, int64_t insecure_skip_verify,
                                char* alpn_csv) {
  sk_string_check_c_safe(ca_path);
  sk_string_check_c_safe(alpn_csv);

  ERR_clear_error();
  sktls_ctx_t* w = (sktls_ctx_t*)calloc(1, sizeof(sktls_ctx_t));
  if (w == NULL) return NULL;

  w->ctx = SSL_CTX_new(TLS_client_method());
  if (w->ctx == NULL) {
    ERR_clear_error();
    free(w);
    return NULL;
  }
  if (SSL_CTX_set_min_proto_version(w->ctx, TLS1_2_VERSION) != 1) {
    ERR_clear_error();
    SSL_CTX_free(w->ctx);
    free(w);
    return NULL;
  }
  SSL_CTX_set_options(w->ctx, SSL_OP_NO_RENEGOTIATION);

  if (insecure_skip_verify != 0) {
    w->verify_peer = 0;
    SSL_CTX_set_verify(w->ctx, SSL_VERIFY_NONE, NULL);
  } else {
    w->verify_peer = 1;
    SSL_CTX_set_verify(w->ctx, SSL_VERIFY_PEER, NULL);
    if (ca_path[0] != '\0') {
      if (SSL_CTX_load_verify_locations(w->ctx, ca_path, NULL) != 1) {
        ERR_clear_error();
        SSL_CTX_free(w->ctx);
        free(w);
        return NULL;
      }
    } else {
      if (SSL_CTX_set_default_verify_paths(w->ctx) != 1) {
        ERR_clear_error();
        SSL_CTX_free(w->ctx);
        free(w);
        return NULL;
      }
    }
  }

  if (alpn_csv[0] != '\0') {
    unsigned char alpn_wire[256];
    int n = configure_alpn_wire(alpn_csv, alpn_wire, sizeof(alpn_wire));
    if (n <= 0 ||
        SSL_CTX_set_alpn_protos(w->ctx, alpn_wire, (unsigned int)n) != 0) {
      ERR_clear_error();
      SSL_CTX_free(w->ctx);
      free(w);
      return NULL;
    }
  }
  return w;
}

void SKIP_sktls_ctx_free(void* raw_ctx) {
  if (raw_ctx == NULL) return;
  sktls_ctx_t* w = (sktls_ctx_t*)raw_ctx;
  if (w->ctx != NULL) {
    SSL_CTX_free(w->ctx);
  }
  free(w);
}

static int sktls_is_eintr_retry(int err, int saved_errno) {
  return (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE ||
          err == SSL_ERROR_SYSCALL) &&
         saved_errno == EINTR;
}

static int sktls_run_handshake(SSL* ssl, int is_server) {
  for (;;) {
    ERR_clear_error();
    errno = 0;
    int rc = is_server ? SSL_accept(ssl) : SSL_connect(ssl);
    int saved_errno = errno;
    if (rc == 1) return 1;
    int err = SSL_get_error(ssl, rc);
    if (sktls_is_eintr_retry(err, saved_errno)) {
      ERR_clear_error();
      continue;
    }
    ERR_clear_error();
    return 0;
  }
}

void* SKIP_sktls_accept(void* raw_ctx, int64_t fd) {
  if (raw_ctx == NULL || fd < 0 || fd > INT_MAX) return NULL;
  sktls_ctx_t* w = (sktls_ctx_t*)raw_ctx;
  ERR_clear_error();
  SSL* ssl = SSL_new(w->ctx);
  if (ssl == NULL) {
    ERR_clear_error();
    return NULL;
  }
  if (!sktls_attach_fd(ssl, (int)fd) || !sktls_run_handshake(ssl, 1)) {
    ERR_clear_error();
    SSL_free(ssl);
    return NULL;
  }
  return ssl;
}

void* SKIP_sktls_connect(void* raw_ctx, int64_t fd, char* sni_host) {
  sk_string_check_c_safe(sni_host);
  if (raw_ctx == NULL || fd < 0 || fd > INT_MAX) return NULL;
  sktls_ctx_t* w = (sktls_ctx_t*)raw_ctx;
  ERR_clear_error();
  SSL* ssl = SSL_new(w->ctx);
  if (ssl == NULL) {
    ERR_clear_error();
    return NULL;
  }
  if (w->verify_peer && sni_host[0] == '\0') {
    ERR_clear_error();
    SSL_free(ssl);
    return NULL;
  }
  if (sni_host[0] != '\0') {
    struct in_addr in4;
    struct in6_addr in6;
    int is_ip = (inet_pton(AF_INET, sni_host, &in4) == 1) ||
                (inet_pton(AF_INET6, sni_host, &in6) == 1);
    if (!is_ip) {
      if (SSL_set_tlsext_host_name(ssl, sni_host) != 1) {
        ERR_clear_error();
        SSL_free(ssl);
        return NULL;
      }
    }
    if (w->verify_peer) {
      X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
      if (param == NULL) {
        ERR_clear_error();
        SSL_free(ssl);
        return NULL;
      }
      if (is_ip) {
        if (X509_VERIFY_PARAM_set1_ip_asc(param, sni_host) != 1) {
          ERR_clear_error();
          SSL_free(ssl);
          return NULL;
        }
      } else {
        if (SSL_set1_host(ssl, sni_host) != 1) {
          ERR_clear_error();
          SSL_free(ssl);
          return NULL;
        }
      }
    }
  }
  if (!sktls_attach_fd(ssl, (int)fd) || !sktls_run_handshake(ssl, 0)) {
    ERR_clear_error();
    SSL_free(ssl);
    return NULL;
  }
  if (w->verify_peer && SSL_get_verify_result(ssl) != X509_V_OK) {
    ERR_clear_error();
    SSL_free(ssl);
    return NULL;
  }
  return ssl;
}

static int64_t sktls_map_ssl_error(int err, int saved_errno, int is_read) {
  if (err == SSL_ERROR_ZERO_RETURN) {
    return is_read ? 0 : (int64_t)(-EPIPE);
  }
  if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
    return (int64_t)(-(saved_errno != 0 ? saved_errno : EAGAIN));
  }
  if (err == SSL_ERROR_SYSCALL) {
    return (int64_t)(-(saved_errno != 0 ? saved_errno : ECONNRESET));
  }
  if (err == SSL_ERROR_SSL) {
    return (int64_t)(-EPROTO);
  }
  return (int64_t)(-EIO);
}

int64_t SKIP_sktls_read(void* raw_ssl, char* buf, int64_t len) {
  if (raw_ssl == NULL || len < 0 || (len > 0 && buf == NULL)) {
    return (int64_t)(-EINVAL);
  }
  if (len == 0) return 0;
  int req = (len > INT_MAX) ? INT_MAX : (int)len;
  SSL* ssl = (SSL*)raw_ssl;
  for (;;) {
    ERR_clear_error();
    errno = 0;
    int n = SSL_read(ssl, buf, req);
    int saved_errno = errno;
    if (n > 0) return (int64_t)n;
    int err = SSL_get_error(ssl, n);
    if (sktls_is_eintr_retry(err, saved_errno)) {
      ERR_clear_error();
      continue;
    }
    ERR_clear_error();
    return sktls_map_ssl_error(err, saved_errno, 1);
  }
}

int64_t SKIP_sktls_write(void* raw_ssl, char* buf, int64_t len) {
  if (raw_ssl == NULL || len < 0 || (len > 0 && buf == NULL)) {
    return (int64_t)(-EINVAL);
  }
  if (len == 0) return 0;
  int req = (len > INT_MAX) ? INT_MAX : (int)len;
  SSL* ssl = (SSL*)raw_ssl;
  for (;;) {
    ERR_clear_error();
    errno = 0;
    int n = SSL_write(ssl, buf, req);
    int saved_errno = errno;
    if (n > 0) return (int64_t)n;
    int err = SSL_get_error(ssl, n);
    if (sktls_is_eintr_retry(err, saved_errno)) {
      ERR_clear_error();
      continue;
    }
    ERR_clear_error();
    return sktls_map_ssl_error(err, saved_errno, 0);
  }
}

void SKIP_sktls_close(void* raw_ssl) {
  if (raw_ssl == NULL) return;
  SSL* ssl = (SSL*)raw_ssl;
  for (;;) {
    ERR_clear_error();
    errno = 0;
    int rc = SSL_shutdown(ssl);
    int saved_errno = errno;
    if (rc >= 0) break;
    int err = SSL_get_error(ssl, rc);
    if (!sktls_is_eintr_retry(err, saved_errno)) break;
  }
  ERR_clear_error();
  SSL_free(ssl);
}
