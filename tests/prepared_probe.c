#include <mysql/mysql.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char** argv) {
  if (argc < 6) { fprintf(stderr, "usage: port user pass db sql\n"); return 2; }
  MYSQL* m = mysql_init(NULL);
  if (!mysql_real_connect(m, "127.0.0.1", argv[2], argv[3], argv[4], atoi(argv[1]), NULL, 0)) {
    fprintf(stderr, "connect: %s\n", mysql_error(m)); return 1;
  }
  MYSQL_STMT* st = mysql_stmt_init(m);
  if (mysql_stmt_prepare(st, argv[5], strlen(argv[5])) != 0) {
    fprintf(stderr, "prepare: %d %s\n", mysql_stmt_errno(st), mysql_stmt_error(st));
    return 1;
  }
  printf("prepare ok params=%lu\n", (unsigned long)mysql_stmt_param_count(st));
  MYSQL_RES* meta = mysql_stmt_result_metadata(st);
  printf("meta=%s fields=%u\n", meta ? "yes" : "null", meta ? mysql_num_fields(meta) : 0);
  if (meta) mysql_free_result(meta);
  if (mysql_stmt_param_count(st) == 2) {
    char v[64] = "hello-ps";
    MYSQL_BIND p[2];
    memset(p, 0, sizeof(p));
    long long idv = 101; unsigned long len = strlen(v);
    if (argc >= 7 && strcmp(argv[6], "si") == 0) {
      p[0].buffer_type = MYSQL_TYPE_STRING; p[0].buffer = v; p[0].buffer_length = sizeof(v); p[0].length = &len;
      p[1].buffer_type = MYSQL_TYPE_LONGLONG; p[1].buffer = &idv; p[1].is_unsigned = 0;
    } else {
      p[0].buffer_type = MYSQL_TYPE_LONGLONG; p[0].buffer = &idv; p[0].is_unsigned = 0;
      p[1].buffer_type = MYSQL_TYPE_STRING; p[1].buffer = v; p[1].buffer_length = sizeof(v); p[1].length = &len;
    }
    if (mysql_stmt_bind_param(st, p) != 0) { fprintf(stderr, "bindp: %s\n", mysql_stmt_error(st)); return 1; }
  } else if (mysql_stmt_param_count(st) == 1) {
    MYSQL_BIND p[1]; memset(p, 0, sizeof(p));
    long long idv = 101;
    p[0].buffer_type = MYSQL_TYPE_LONGLONG; p[0].buffer = &idv; p[0].is_unsigned = 0;
    if (mysql_stmt_bind_param(st, p) != 0) { fprintf(stderr, "bindp: %s\n", mysql_stmt_error(st)); return 1; }
  }
  if (mysql_stmt_execute(st) != 0) { fprintf(stderr, "execute: %d %s\n", mysql_stmt_errno(st), mysql_stmt_error(st)); return 1; }
  printf("execute ok affected=%llu\n", (unsigned long long)mysql_stmt_affected_rows(st));
  meta = mysql_stmt_result_metadata(st);
  if (meta) {
    unsigned n = mysql_num_fields(meta); MYSQL_FIELD* f = mysql_fetch_fields(meta);
    printf("result fields=%u:", n);
    for (unsigned i=0;i<n;i++) printf(" %s(type=%d)", f[i].name, f[i].type);
    printf("\n");
    MYSQL_BIND b[8]; char bufs[8][128]; unsigned long lens[8]; bool isnull[8];
    memset(b, 0, sizeof(b));
    for (unsigned i=0;i<n && i<8;i++) {
      b[i].buffer_type = MYSQL_TYPE_STRING; b[i].buffer = bufs[i]; b[i].buffer_length = sizeof(bufs[i]); b[i].length = &lens[i]; b[i].is_null = &isnull[i];
    }
    mysql_stmt_bind_result(st, b);
    while (mysql_stmt_fetch(st) == 0) {
      printf("row:");
      for (unsigned i=0;i<n && i<8;i++) { if (isnull[i]) printf(" NULL"); else printf(" %.*s", (int)lens[i], bufs[i]); }
      printf("\n");
    }
    mysql_free_result(meta);
  }
  mysql_stmt_close(st); mysql_close(m); return 0;
}
