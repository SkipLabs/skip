#include <errno.h>
#include <libpq-fe.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

extern void sk_string_check_c_safe(char* str);

// PostgreSQL epoch is 2000-01-01 00:00:00 UTC (946684800 seconds after Unix).
static int64_t pg_current_timestamp_us(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  int64_t unix_us = (int64_t)tv.tv_sec * 1000000LL + (int64_t)tv.tv_usec;
  return unix_us - 946684800000000LL;
}

static void write_be64(unsigned char* dst, uint64_t v) {
  dst[0] = (unsigned char)((v >> 56) & 0xFF);
  dst[1] = (unsigned char)((v >> 48) & 0xFF);
  dst[2] = (unsigned char)((v >> 40) & 0xFF);
  dst[3] = (unsigned char)((v >> 32) & 0xFF);
  dst[4] = (unsigned char)((v >> 24) & 0xFF);
  dst[5] = (unsigned char)((v >> 16) & 0xFF);
  dst[6] = (unsigned char)((v >> 8) & 0xFF);
  dst[7] = (unsigned char)(v & 0xFF);
}

typedef struct {
  PGconn* conn;
  char* pending_copy;
  int pending_len;
} skpg_handle_t;

void* SKIP_skpg_connect(char* conninfo) {
  sk_string_check_c_safe(conninfo);
  const char* keywords[4] = {"dbname", "replication", "client_encoding", NULL};
  const char* values[4] = {conninfo, "database", "UTF8", NULL};
  PGconn* conn = PQconnectdbParams(keywords, values, 1);
  if (conn == NULL) return NULL;
  if (PQstatus(conn) != CONNECTION_OK) {
    fprintf(stderr, "skdb-pg connect failed: %s\n", PQerrorMessage(conn));
    PQfinish(conn);
    return NULL;
  }
  skpg_handle_t* h = (skpg_handle_t*)calloc(1, sizeof(skpg_handle_t));
  if (h == NULL) {
    PQfinish(conn);
    return NULL;
  }
  h->conn = conn;
  return (void*)h;
}

int64_t SKIP_skpg_start_logical_replication(void* raw_h, char* slot,
                                            char* publication) {
  sk_string_check_c_safe(slot);
  sk_string_check_c_safe(publication);
  if (raw_h == NULL || slot[0] == '\0' || publication[0] == '\0') {
    return (int64_t)(-EINVAL);
  }
  skpg_handle_t* h = (skpg_handle_t*)raw_h;
  PGconn* conn = h->conn;
  char* esc_slot = PQescapeIdentifier(conn, slot, strlen(slot));
  if (esc_slot == NULL) return (int64_t)(-ENOMEM);
  // publication_names is parsed by pgoutput as an identifier list: quote as an
  // identifier first, then wrap as a SQL string literal.
  char* esc_pub_id = PQescapeIdentifier(conn, publication, strlen(publication));
  if (esc_pub_id == NULL) {
    PQfreemem(esc_slot);
    return (int64_t)(-ENOMEM);
  }
  char* esc_pub = PQescapeLiteral(conn, esc_pub_id, strlen(esc_pub_id));
  PQfreemem(esc_pub_id);
  if (esc_pub == NULL) {
    PQfreemem(esc_slot);
    return (int64_t)(-ENOMEM);
  }

  size_t cap = strlen(esc_slot) + strlen(esc_pub) + 128;
  char* sql = (char*)malloc(cap);
  if (sql == NULL) {
    PQfreemem(esc_slot);
    PQfreemem(esc_pub);
    return (int64_t)(-ENOMEM);
  }
  int n = snprintf(sql, cap,
                   "START_REPLICATION SLOT %s LOGICAL 0/0 "
                   "(proto_version '1', publication_names %s)",
                   esc_slot, esc_pub);
  PQfreemem(esc_slot);
  PQfreemem(esc_pub);
  if (n < 0 || (size_t)n >= cap) {
    free(sql);
    return (int64_t)(-EINVAL);
  }

  PGresult* res = PQexec(conn, sql);
  free(sql);
  if (res == NULL) {
    fprintf(stderr, "skdb-pg START_REPLICATION failed: %s\n",
            PQerrorMessage(conn));
    return (int64_t)(-EIO);
  }
  ExecStatusType st = PQresultStatus(res);
  PQclear(res);
  if (st != PGRES_COPY_BOTH) {
    fprintf(stderr, "skdb-pg START_REPLICATION unexpected status %d: %s\n",
            (int)st, PQerrorMessage(conn));
    return (int64_t)(-EPROTO);
  }
  return 0;
}

// Blocking read of the next COPY_BOTH message, buffered in C until consumed by
// `SKIP_skpg_take_copy_data`. Returns >0 byte length, 0 on clean EOF, or
// -errno.
int64_t SKIP_skpg_next_copy_len(void* raw_h) {
  if (raw_h == NULL) return (int64_t)(-EINVAL);
  skpg_handle_t* h = (skpg_handle_t*)raw_h;
  if (h->pending_copy != NULL) {
    PQfreemem(h->pending_copy);
    h->pending_copy = NULL;
    h->pending_len = 0;
  }
  char* copy_buf = NULL;
  int n = PQgetCopyData(h->conn, &copy_buf, 0);
  if (n == -1) {
    // End of COPY stream: drain final PGresult(s) to distinguish clean EOF
    // from server-side replication errors.
    int had_err = 0;
    PGresult* res;
    while ((res = PQgetResult(h->conn)) != NULL) {
      ExecStatusType st = PQresultStatus(res);
      if (st != PGRES_COMMAND_OK) {
        fprintf(stderr, "skdb-pg COPY stream ended with error (%d): %s\n",
                (int)st, PQerrorMessage(h->conn));
        had_err = 1;
      }
      PQclear(res);
    }
    return had_err ? (int64_t)(-EIO) : 0;
  }
  if (n < -1 || copy_buf == NULL) {
    if (copy_buf != NULL) PQfreemem(copy_buf);
    fprintf(stderr, "skdb-pg PQgetCopyData failed: %s\n",
            PQerrorMessage(h->conn));
    return (int64_t)(-EIO);
  }
  h->pending_copy = copy_buf;
  h->pending_len = n;
  return (int64_t)n;
}

int64_t SKIP_skpg_take_copy_data(void* raw_h, char* buf, int64_t cap) {
  if (raw_h == NULL || buf == NULL) return (int64_t)(-EINVAL);
  skpg_handle_t* h = (skpg_handle_t*)raw_h;
  if (h->pending_copy == NULL || h->pending_len < 0) {
    return (int64_t)(-EINVAL);
  }
  int n = h->pending_len;
  if (cap < (int64_t)n) {
    return (int64_t)(-ENOBUFS);
  }
  if (n > 0) {
    memcpy(buf, h->pending_copy, (size_t)n);
  }
  PQfreemem(h->pending_copy);
  h->pending_copy = NULL;
  h->pending_len = 0;
  return (int64_t)n;
}

int64_t SKIP_skpg_send_standby_status(void* raw_h, int64_t recv_lsn,
                                      int64_t flush_lsn, int64_t apply_lsn,
                                      int64_t request_reply) {
  if (raw_h == NULL) return (int64_t)(-EINVAL);
  skpg_handle_t* h = (skpg_handle_t*)raw_h;
  PGconn* conn = h->conn;
  unsigned char msg[34];
  msg[0] = 'r';
  write_be64(msg + 1, (uint64_t)recv_lsn);
  write_be64(msg + 9, (uint64_t)flush_lsn);
  write_be64(msg + 17, (uint64_t)apply_lsn);
  write_be64(msg + 25, (uint64_t)pg_current_timestamp_us());
  msg[33] = (request_reply != 0) ? 1 : 0;

  if (PQputCopyData(conn, (const char*)msg, (int)sizeof(msg)) != 1) {
    return (int64_t)(-EIO);
  }
  if (PQflush(conn) != 0) {
    return (int64_t)(-EIO);
  }
  return 0;
}

void SKIP_skpg_close(void* raw_h) {
  if (raw_h == NULL) return;
  skpg_handle_t* h = (skpg_handle_t*)raw_h;
  if (h->pending_copy != NULL) {
    PQfreemem(h->pending_copy);
    h->pending_copy = NULL;
  }
  if (h->conn != NULL) {
    PQfinish(h->conn);
    h->conn = NULL;
  }
  free(h);
}
