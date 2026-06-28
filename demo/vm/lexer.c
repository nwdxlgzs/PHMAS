/**
 * Lexer — Tokenizer for the VM language
 *
 * Hand-coded lexer for a C-like scripting language.
 * Tokens: identifiers, keywords, numbers, strings, operators, delimiters.
 */

#include "compiler.h"
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

/* ================================================================
 * Keyword table
 * ================================================================ */

typedef struct {
    const char* word;
    uint32_t    len;
    TkType   type;
} Keyword;

static Keyword keywords[] = {
    {"var",      3, TOK_VAR},
    {"def",      3, TOK_DEF},
    {"if",       2, TOK_IF},
    {"else",     4, TOK_ELSE},
    {"while",    5, TOK_WHILE},
    {"for",      3, TOK_FOR},
    {"return",   6, TOK_RETURN},
    {"break",    5, TOK_BREAK},
    {"continue", 8, TOK_CONTINUE},
    {"true",     4, TOK_TRUE},
    {"false",    5, TOK_FALSE},
    {"nil",      3, TOK_NIL},
    {"fn",       2, TOK_FN},
    {"import",   6, TOK_IMPORT},
    {"try",      3, TOK_TRY},
    {"catch",    5, TOK_CATCH},
    {"throw",    5, TOK_THROW},
    {"in",       2, TOK_IN},
    {NULL, 0, TOK_EOF}
};

/* ================================================================
 * Lexer Init
 * ================================================================ */

void lexer_init(Lexer* lexer, const char* source, const char* filename) {
    lexer->source = source;
    lexer->filename = filename;
    lexer->current = source;
    lexer->line = 1;
    lexer->column = 1;
    lexer->line_start = source;
    lexer->had_error = false;
    lexer->error_msg[0] = '\0';
}

/* ================================================================
 * Character helpers
 * ================================================================ */

static bool lex_is_eof(Lexer* lexer) {
    return *lexer->current == '\0';
}

static char lex_peek(Lexer* lexer) {
    return *lexer->current;
}

static char lex_peek_next(Lexer* lexer) {
    if (lex_is_eof(lexer)) return '\0';
    return lexer->current[1];
}

static char lex_advance(Lexer* lexer) {
    char c = *lexer->current++;
    if (c == '\n') {
        lexer->line++;
        lexer->column = 1;
        lexer->line_start = lexer->current;
    } else {
        lexer->column++;
    }
    return c;
}

static bool lex_match(Lexer* lexer, char expected) {
    if (lex_is_eof(lexer) || *lexer->current != expected) return false;
    lex_advance(lexer);
    return true;
}

static void lex_skip_whitespace(Lexer* lexer) {
    while (!lex_is_eof(lexer)) {
        char c = lex_peek(lexer);
        switch (c) {
            case ' ': case '\r': case '\t':
                lex_advance(lexer);
                break;
            case '\n':
                lex_advance(lexer);
                break;
            case '/':
                if (lex_peek_next(lexer) == '/') {
                    /* Line comment */
                    while (!lex_is_eof(lexer) && lex_peek(lexer) != '\n')
                        lex_advance(lexer);
                } else if (lex_peek_next(lexer) == '*') {
                    /* Block comment */
                    lex_advance(lexer); lex_advance(lexer); /* skip start */
                    while (!lex_is_eof(lexer)) {
                        if (lex_peek(lexer) == '*' && lex_peek_next(lexer) == '/') {
                            lex_advance(lexer); lex_advance(lexer);
                            break;
                        }
                        lex_advance(lexer);
                    }
                } else {
                    return; /* division operator — let caller handle */
                }
                break;
            default:
                return;
        }
    }
}

/* ================================================================
 * Token creation
 * ================================================================ */

static Token lex_make_token(Lexer* lexer, TkType type) {
    Token token;
    token.type = type;
    /* start = position of the character just consumed (lex_advance was called before) */
    token.start = lexer->current - 1;
    token.length = 1; /* single-char token by default; multi-char callers adjust */
    token.line = lexer->line;
    /* column = position of the character that was just read */
    token.column = lexer->column > 0 ? lexer->column - 1 : 0;
    return token;
}

static Token lex_make_error(Lexer* lexer, const char* msg) {
    Token token;
    token.type = TOK_ERROR;
    token.start = msg;
    token.length = (uint32_t)strlen(msg);
    token.line = lexer->line;
    token.column = lexer->column;
    return token;
}

/* ================================================================
 * Identifier / Keyword
 * ================================================================ */

static TkType lex_ident_type(const char* start, uint32_t len) {
    for (int i = 0; keywords[i].word != NULL; i++) {
        if (keywords[i].len == len &&
            memcmp(keywords[i].word, start, len) == 0) {
            return keywords[i].type;
        }
    }
    return TOK_IDENT;
}

static Token lex_identifier(Lexer* lexer) {
    const char* start = lexer->current - 1; /* already advanced past first char */
    while (!lex_is_eof(lexer)) {
        char c = lex_peek(lexer);
        if (isalnum((unsigned char)c) || c == '_') {
            lex_advance(lexer);
        } else {
            break;
        }
    }

    uint32_t len = (uint32_t)(lexer->current - start);
    Token token;
    token.type = lex_ident_type(start, len);
    token.start = start;
    token.length = len;
    token.line = lexer->line;
    token.column = lexer->column - len;
    return token;
}

/* ================================================================
 * Number (int or float)
 * ================================================================ */

static Token lex_number(Lexer* lexer) {
    const char* start = lexer->current - 1;
    TkType type = TOK_INTEGER;

    /* Integer part */
    while (!lex_is_eof(lexer) && isdigit((unsigned char)lex_peek(lexer)))
        lex_advance(lexer);

    /* Fractional part */
    if (lex_peek(lexer) == '.' && isdigit((unsigned char)lex_peek_next(lexer))) {
        type = TOK_FLOAT;
        lex_advance(lexer); /* consume '.' */
        while (!lex_is_eof(lexer) && isdigit((unsigned char)lex_peek(lexer)))
            lex_advance(lexer);
    }

    /* Exponent */
    if (lex_peek(lexer) == 'e' || lex_peek(lexer) == 'E') {
        type = TOK_FLOAT;
        lex_advance(lexer);
        if (lex_peek(lexer) == '+' || lex_peek(lexer) == '-')
            lex_advance(lexer);
        while (!lex_is_eof(lexer) && isdigit((unsigned char)lex_peek(lexer)))
            lex_advance(lexer);
    }

    Token token;
    token.type = type;
    token.start = start;
    token.length = (uint32_t)(lexer->current - start);
    token.line = lexer->line;
    token.column = lexer->column - token.length;
    return token;
}

/* ================================================================
 * String literal
 * ================================================================ */

static Token lex_string(Lexer* lexer) {
    const char* start = lexer->current; /* skip opening quote */
    while (!lex_is_eof(lexer) && lex_peek(lexer) != '"') {
        if (lex_peek(lexer) == '\\') {
            lex_advance(lexer); /* skip backslash */
            if (!lex_is_eof(lexer)) lex_advance(lexer); /* skip escaped char */
        } else if (lex_peek(lexer) == '\n') {
            return lex_make_error(lexer, "unterminated string");
        } else {
            lex_advance(lexer);
        }
    }

    if (lex_is_eof(lexer)) {
        return lex_make_error(lexer, "unterminated string");
    }

    /* Consume closing quote */
    lex_advance(lexer);

    Token token;
    token.type = TOK_STRING;
    token.start = start;
    token.length = (uint32_t)(lexer->current - start - 1); /* exclude closing quote */
    token.line = lexer->line;
    token.column = lexer->column - token.length - 1;
    return token;
}

/* ================================================================
 * Next Token
 * ================================================================ */

Token lexer_next(Lexer* lexer) {
    lex_skip_whitespace(lexer);

    if (lex_is_eof(lexer)) {
        return lex_make_token(lexer, TOK_EOF);
    }

    char c = lex_advance(lexer);

    /* Single-character tokens */
    switch (c) {
        case '(': return lex_make_token(lexer, TOK_LPAREN);
        case ')': return lex_make_token(lexer, TOK_RPAREN);
        case '{': return lex_make_token(lexer, TOK_LBRACE);
        case '}': return lex_make_token(lexer, TOK_RBRACE);
        case '[': return lex_make_token(lexer, TOK_LBRACKET);
        case ']': return lex_make_token(lexer, TOK_RBRACKET);
        case ',': return lex_make_token(lexer, TOK_COMMA);
        case '.': return lex_make_token(lexer, TOK_DOT);
        case ';': return lex_make_token(lexer, TOK_SEMICOLON);
        case ':': return lex_make_token(lexer, TOK_COLON);
        case '~': return lex_make_token(lexer, TOK_TILDE);
        case '^': return lex_make_token(lexer, TOK_CARET);
    }

    /* Multi-character tokens */
    switch (c) {
        case '+':
            if (lex_match(lexer, '=')) return lex_make_token(lexer, TOK_PLUS_EQ);
            return lex_make_token(lexer, TOK_PLUS);
        case '-':
            if (lex_match(lexer, '=')) return lex_make_token(lexer, TOK_MINUS_EQ);
            return lex_make_token(lexer, TOK_MINUS);
        case '*':
            if (lex_match(lexer, '=')) return lex_make_token(lexer, TOK_STAR_EQ);
            if (lex_match(lexer, '*')) return lex_make_token(lexer, TOK_STAR_STAR);
            return lex_make_token(lexer, TOK_STAR);
        case '/':
            if (lex_match(lexer, '=')) return lex_make_token(lexer, TOK_SLASH_EQ);
            return lex_make_token(lexer, TOK_SLASH);
        case '%':
            return lex_make_token(lexer, TOK_PERCENT);
        case '=':
            if (lex_match(lexer, '=')) return lex_make_token(lexer, TOK_EQ_EQ);
            return lex_make_token(lexer, TOK_EQ);
        case '!':
            if (lex_match(lexer, '=')) return lex_make_token(lexer, TOK_BANG_EQ);
            return lex_make_token(lexer, TOK_BANG);
        case '<':
            if (lex_match(lexer, '=')) return lex_make_token(lexer, TOK_LE);
            if (lex_match(lexer, '<')) return lex_make_token(lexer, TOK_LT_LT);
            return lex_make_token(lexer, TOK_LT);
        case '>':
            if (lex_match(lexer, '=')) return lex_make_token(lexer, TOK_GE);
            if (lex_match(lexer, '>')) {
                if (lex_match(lexer, '>')) return lex_make_token(lexer, TOK_GT_GT_GT);
                return lex_make_token(lexer, TOK_GT_GT);
            }
            return lex_make_token(lexer, TOK_GT);
        case '&':
            if (lex_match(lexer, '&')) return lex_make_token(lexer, TOK_AMP_AMP);
            return lex_make_token(lexer, TOK_AMP);
        case '|':
            if (lex_match(lexer, '|')) return lex_make_token(lexer, TOK_PIPE_PIPE);
            return lex_make_token(lexer, TOK_PIPE);
        case '"':
            return lex_string(lexer);
    }

    /* Numbers */
    if (isdigit((unsigned char)c)) {
        return lex_number(lexer);
    }

    /* Identifiers */
    if (isalpha((unsigned char)c) || c == '_') {
        return lex_identifier(lexer);
    }

    return lex_make_error(lexer, "unexpected character");
}

/* ================================================================
 * Token type name (for debugging)
 * ================================================================ */

const char* token_type_name(TkType type) {
    switch (type) {
        case TOK_LPAREN:    return "'('";
        case TOK_RPAREN:    return "')'";
        case TOK_LBRACE:    return "'{'";
        case TOK_RBRACE:    return "'}'";
        case TOK_LBRACKET:  return "'['";
        case TOK_RBRACKET:  return "']'";
        case TOK_COMMA:     return "','";
        case TOK_DOT:       return "'.'";
        case TOK_SEMICOLON: return "';'";
        case TOK_COLON:     return "':'";
        case TOK_PLUS:      return "'+'";
        case TOK_MINUS:     return "'-'";
        case TOK_STAR:      return "'*'";
        case TOK_SLASH:     return "'/'";
        case TOK_PERCENT:   return "'%'";
        case TOK_EQ:        return "'='";
        case TOK_EQ_EQ:     return "'=='";
        case TOK_BANG:      return "'!'";
        case TOK_BANG_EQ:   return "'!='";
        case TOK_LT:        return "'<'";
        case TOK_LE:        return "'<='";
        case TOK_GT:        return "'>'";
        case TOK_GE:        return "'>='";
        case TOK_AMP:       return "'&'";
        case TOK_AMP_AMP:   return "'&&'";
        case TOK_PIPE:      return "'|'";
        case TOK_PIPE_PIPE: return "'||'";
        case TOK_TILDE:     return "'~'";
        case TOK_CARET:     return "'^'";
        case TOK_INTEGER:   return "integer";
        case TOK_FLOAT:     return "float";
        case TOK_STRING:    return "string";
        case TOK_IDENT:     return "identifier";
        case TOK_VAR:       return "'var'";
        case TOK_DEF:       return "'def'";
        case TOK_IF:        return "'if'";
        case TOK_ELSE:      return "'else'";
        case TOK_WHILE:     return "'while'";
        case TOK_FOR:       return "'for'";
        case TOK_RETURN:    return "'return'";
        case TOK_BREAK:     return "'break'";
        case TOK_CONTINUE:  return "'continue'";
        case TOK_TRUE:      return "'true'";
        case TOK_FALSE:     return "'false'";
        case TOK_NIL:       return "'nil'";
        case TOK_FN:        return "'fn'";
        case TOK_IMPORT:    return "'import'";
        case TOK_TRY:       return "'try'";
        case TOK_CATCH:     return "'catch'";
        case TOK_THROW:     return "'throw'";
        case TOK_IN:        return "'in'";
        case TOK_EOF:       return "end of file";
        case TOK_ERROR:     return "error";
        default:            return "unknown";
    }
}
