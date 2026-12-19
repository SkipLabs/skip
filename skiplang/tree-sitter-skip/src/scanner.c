#include "tree_sitter/parser.h"

enum TokenType {
  STRING_CONTENT,
  TEMPLATE_CONTENT,
  ERROR_SENTINEL,
};

void* tree_sitter_skip_external_scanner_create(void) {
  return NULL;
}

void tree_sitter_skip_external_scanner_destroy(void* payload) {
  (void)payload;
}

unsigned tree_sitter_skip_external_scanner_serialize(void* payload,
                                                     char* buffer) {
  (void)payload;
  (void)buffer;
  return 0;
}

void tree_sitter_skip_external_scanner_deserialize(void* payload,
                                                   const char* buffer,
                                                   unsigned length) {
  (void)payload;
  (void)buffer;
  (void)length;
}

bool tree_sitter_skip_external_scanner_scan(void* payload, TSLexer* lexer,
                                            const bool* valid_symbols) {
  (void)payload;

  // Never match during error recovery (when all external tokens are valid).
  if (valid_symbols[ERROR_SENTINEL]) {
    return false;
  }

  if (valid_symbols[STRING_CONTENT]) {
    bool has_content = false;
    while (!lexer->eof(lexer) && lexer->lookahead != '"' &&
           lexer->lookahead != '\\' && lexer->lookahead != '\n' &&
           lexer->lookahead != '\r') {
      lexer->advance(lexer, false);
      has_content = true;
    }
    if (has_content) {
      lexer->mark_end(lexer);
      lexer->result_symbol = STRING_CONTENT;
      return true;
    }
    return false;
  }

  if (valid_symbols[TEMPLATE_CONTENT]) {
    bool has_content = false;
    while (!lexer->eof(lexer) && lexer->lookahead != '`' &&
           lexer->lookahead != '\\') {
      if (lexer->lookahead == '$') {
        lexer->mark_end(lexer);
        lexer->advance(lexer, false);
        if (lexer->lookahead == '{') {
          if (has_content) {
            lexer->result_symbol = TEMPLATE_CONTENT;
            return true;
          }
          return false;
        }
        has_content = true;
        continue;
      }
      lexer->advance(lexer, false);
      has_content = true;
    }
    if (has_content) {
      lexer->mark_end(lexer);
      lexer->result_symbol = TEMPLATE_CONTENT;
      return true;
    }
    return false;
  }

  return false;
}
