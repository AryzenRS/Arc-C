#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
   // Structure & Layout
   TOK_EOF = 0,
   TOK_NEWLINE,
   TOK_INDENT,
   TOK_DEDENT,
   TOK_DOC_COMMENT,

   // Literals & Identifiers
   TOK_IDENT,
   TOK_NUMBER,
   TOK_STRING,
   TOK_CHAR,

   // Arc-C & Structural Keywords
   TOK_KW_FEAT,
   TOK_KW_EXPORT,
   TOK_KW_DEFER,
   TOK_KW_STRUCT,
   TOK_KW_ENUM,
   TOK_KW_UNION,
   TOK_KW_TYPEDEF,
   TOK_KW_IF,
   TOK_KW_ELSE,
   TOK_KW_FOR,
   TOK_KW_WHILE,
   TOK_KW_SWITCH,
   TOK_KW_RETURN,

   // Delimiters & Operators
   TOK_LPAREN,       // (
   TOK_RPAREN,       // )
   TOK_LBRACKET,     // [
   TOK_RBRACKET,     // ]
   TOK_LBRACE,       // {
   TOK_RBRACE,       // }
   TOK_COLON,        // :
   TOK_DOUBLE_COLON, // ::
   TOK_SEMI,         // ;
   TOK_COMMA,        // ,
   TOK_DOT,          // .
   TOK_ARROW,        // ->
   TOK_QMARK_DOT,    // ?.
   TOK_QMARK_QMARK,  // ??
   TOK_GT,           // >
   TOK_LT,           // <
   TOK_STAR,         // *
   TOK_AMP,          // &
   TOK_ASSIGN,       // =
   TOK_OP            // Other C operators (+, -, ==, !=, ++, etc.)
} TokenType;

typedef struct {
   TokenType type;
   const char* start;
   int length;
   int line;
   bool spaceBefore;
   bool spaceAfter;
} Token;

typedef struct {
   Token* items;
   int count;
   int capacity;
} TokenList;

typedef struct {
   const char* cursor;
   int line;
   int indentWidth;
   int indentLevel;
   bool pendingBlock;
   int pendingDedents;
   int parenDepth;
   bool atLineStart;
} Lexer;

// Forward declarations
char* loadInFile(const char* fileAddress);
TokenList tokenize(const char* bufferStart);
TokenList applyUFCS(const TokenList* input);
void printTokens(const TokenList* list);
const char* tokenTypeName(TokenType type);
void emitC(const TokenList* tokens, FILE* out);

int main(int argc, char** argv) {
   if (argc < 2) {
      fprintf(stderr, "Usage: ARC-C <file.arcc>\n");
      return 1;
   }

   char* bufferStart = loadInFile(argv[1]);
   if (bufferStart == NULL) {
      fprintf(stderr, "File loading failed!\n");
      return 1;
   }

   // Lex, rewrite UFCS, and emit C
   TokenList rawTokens = tokenize(bufferStart);
   TokenList tokens = applyUFCS(&rawTokens);
   free(rawTokens.items);

   emitC(&tokens, stdout);

   // Cleanup
   free(tokens.items);
   free(bufferStart);
   return 0;
}

static void addToken(TokenList* list, Token tok) {
   if (list->count >= list->capacity) {
      list->capacity = (list->capacity == 0) ? 256 : list->capacity * 2;
      list->items = realloc(list->items, sizeof(Token) * (size_t)list->capacity);
      if (list->items == NULL) {
         fprintf(stderr, "Out of memory while processing tokens!\n");
         exit(1);
      }
   }
   list->items[list->count] = tok;
   list->count += 1;
}

static Token makeSyntheticToken(TokenType type, const char* text, int line, bool spaceBefore, bool spaceAfter) {
   Token tok;
   tok.type = type;
   tok.start = text;
   tok.length = (int)strlen(text);
   tok.line = line;
   tok.spaceBefore = spaceBefore;
   tok.spaceAfter = spaceAfter;
   return tok;
}

static TokenType checkKeyword(const char* start, int length) {
#define MATCH(kw, tok) if (length == (int)strlen(kw) && memcmp(start, kw, (size_t)length) == 0) return tok
   MATCH("feat", TOK_KW_FEAT);
   MATCH("export", TOK_KW_EXPORT);
   MATCH("defer", TOK_KW_DEFER);
   MATCH("struct", TOK_KW_STRUCT);
   MATCH("enum", TOK_KW_ENUM);
   MATCH("union", TOK_KW_UNION);
   MATCH("typedef", TOK_KW_TYPEDEF);
   MATCH("if", TOK_KW_IF);
   MATCH("else", TOK_KW_ELSE);
   MATCH("for", TOK_KW_FOR);
   MATCH("while", TOK_KW_WHILE);
   MATCH("switch", TOK_KW_SWITCH);
   MATCH("return", TOK_KW_RETURN);
#undef MATCH
   return TOK_IDENT;
}

static bool isSpaceOrBoundary(char c) {
   return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\0';
}

static Token nextToken(Lexer* lex) {
   while (true) {
      // 1. Flush any queued multi-level dedents first
      if (lex->pendingDedents > 0) {
         lex->pendingDedents -= 1;
         return (Token) { TOK_DEDENT, lex->cursor, 0, lex->line, false, false };
      }

      // 2. Handle start-of-line indentation (skipping blank and comment-only lines)
      while (lex->atLineStart) {
         int spaces = 0;
         while (*lex->cursor == ' ' || *lex->cursor == '\t' || *lex->cursor == '\r') {
            if (*lex->cursor == '\t') {
               fprintf(stderr, "Line %d: Tabs are not allowed for indentation in Arc-C.\n", lex->line);
               exit(1);
            }
            if (*lex->cursor == ' ') {
               spaces += 1;
            }
            lex->cursor += 1;
         }

         // Blank line: consume newline and keep scanning next line
         if (*lex->cursor == '\n') {
            lex->cursor += 1;
            lex->line += 1;
            continue;
         }

         // Comment-only line (regular //): skip to newline and keep scanning
         if (lex->cursor[0] == '/' && lex->cursor[1] == '/' && lex->cursor[2] != '/') {
            while (*lex->cursor != '\n' && *lex->cursor != '\0') {
               lex->cursor += 1;
            }
            continue;
         }

         lex->atLineStart = false;

         // End of file: let EOF handler close remaining blocks
         if (*lex->cursor == '\0') break;

         // Compare indent only when not inside (...) or [...]
         if (lex->parenDepth == 0) {
            int currentIndent = lex->indentLevel * lex->indentWidth;

            if (spaces > currentIndent) {
               if (lex->pendingBlock) {
                  lex->pendingBlock = false;
                  if (lex->indentWidth == 0) {
                     if (spaces < 2) {
                        fprintf(stderr, "Line %d: Indentation must be at least 2 spaces (got %d).\n", lex->line, spaces);
                        exit(1);
                     }
                     lex->indentWidth = spaces;
                  }
                  if (spaces != currentIndent + lex->indentWidth) {
                     fprintf(stderr, "Line %d: Expected %d spaces of indentation, got %d.\n",
                        lex->line, currentIndent + lex->indentWidth, spaces);
                     exit(1);
                  }
                  lex->indentLevel += 1;
                  return (Token) { TOK_INDENT, lex->cursor, 0, lex->line, false, false };
               }
            }
            else {
               lex->pendingBlock = false;
               if (spaces < currentIndent) {
                  if (lex->indentWidth == 0 || spaces % lex->indentWidth != 0) {
                     fprintf(stderr, "Line %d: Inconsistent dedent (%d spaces).\n", lex->line, spaces);
                     exit(1);
                  }
                  int targetLevel = spaces / lex->indentWidth;
                  lex->pendingDedents = lex->indentLevel - targetLevel;
                  lex->indentLevel = targetLevel;
                  if (lex->pendingDedents > 0) {
                     lex->pendingDedents -= 1;
                     return (Token) { TOK_DEDENT, lex->cursor, 0, lex->line, false, false };
                  }
               }
            }
         }
      }

      // 3. Skip mid-line horizontal whitespace
      bool spaceBefore = false;
      while (*lex->cursor == ' ' || *lex->cursor == '\t' || *lex->cursor == '\r') {
         spaceBefore = true;
         lex->cursor += 1;
      }

      // 4. Check EOF (closing any remaining open indent levels)
      if (*lex->cursor == '\0') {
         if (lex->indentLevel > 0) {
            lex->indentLevel -= 1;
            return (Token) { TOK_DEDENT, lex->cursor, 0, lex->line, false, false };
         }
         return (Token) { TOK_EOF, lex->cursor, 0, lex->line, false, false };
      }

      // 5. Check Newline
      if (*lex->cursor == '\n') {
         const char* start = lex->cursor;
         int tokLine = lex->line;
         lex->cursor += 1;
         lex->line += 1;
         lex->atLineStart = true;
         if (lex->parenDepth == 0) {
            return (Token) { TOK_NEWLINE, start, 1, tokLine, spaceBefore, true };
         }
         continue;
      }

      // 6. Comments: /// kept as doc comment, // and /* */ skipped
      if (lex->cursor[0] == '/' && lex->cursor[1] == '/') {
         if (lex->cursor[2] == '/') {
            const char* start = lex->cursor;
            while (*lex->cursor != '\n' && *lex->cursor != '\0') {
               lex->cursor += 1;
            }
            int len = (int)(lex->cursor - start);
            return (Token) { TOK_DOC_COMMENT, start, len, lex->line, spaceBefore, true };
         }
         while (*lex->cursor != '\n' && *lex->cursor != '\0') {
            lex->cursor += 1;
         }
         continue;
      }
      if (lex->cursor[0] == '/' && lex->cursor[1] == '*') {
         lex->cursor += 2;
         while (*lex->cursor != '\0' && !(lex->cursor[0] == '*' && lex->cursor[1] == '/')) {
            if (*lex->cursor == '\n') {
               lex->line += 1;
            }
            lex->cursor += 1;
         }
         if (*lex->cursor != '\0') {
            lex->cursor += 2;
         }
         continue;
      }

      const char* start = lex->cursor;
      char c = *lex->cursor;

      // 7. Identifiers & Keywords
      if (isalpha((unsigned char)c) || c == '_') {
         while (isalnum((unsigned char)*lex->cursor) || *lex->cursor == '_') {
            lex->cursor += 1;
         }
         int len = (int)(lex->cursor - start);
         lex->pendingBlock = false;
         return (Token) { checkKeyword(start, len), start, len, lex->line, spaceBefore, isSpaceOrBoundary(*lex->cursor) };
      }

      // 8. Numbers (ints, floats, hex)
      if (isdigit((unsigned char)c)) {
         while (isalnum((unsigned char)*lex->cursor) || *lex->cursor == '.') {
            lex->cursor += 1;
         }
         int len = (int)(lex->cursor - start);
         lex->pendingBlock = false;
         return (Token) { TOK_NUMBER, start, len, lex->line, spaceBefore, isSpaceOrBoundary(*lex->cursor) };
      }

      // 9. Strings & Char Literals
      if (c == '"' || c == '\'') {
         char quote = c;
         lex->cursor += 1;
         while (*lex->cursor != '\0' && *lex->cursor != quote) {
            if (*lex->cursor == '\\' && lex->cursor[1] != '\0') {
               lex->cursor += 1;
            }
            if (*lex->cursor == '\n') {
               lex->line += 1;
            }
            lex->cursor += 1;
         }
         if (*lex->cursor == quote) {
            lex->cursor += 1;
         }
         int len = (int)(lex->cursor - start);
         TokenType kind = (quote == '"') ? TOK_STRING : TOK_CHAR;
         lex->pendingBlock = false;
         return (Token) { kind, start, len, lex->line, spaceBefore, isSpaceOrBoundary(*lex->cursor) };
      }

      // 10. Multi-character Operators & Punctuation
      char next = lex->cursor[1];
      if (c == ':' && next == ':') { lex->cursor += 2; lex->pendingBlock = false; return (Token) { TOK_DOUBLE_COLON, start, 2, lex->line, spaceBefore, isSpaceOrBoundary(*lex->cursor) }; }
      if (c == '-' && next == '>') { lex->cursor += 2; lex->pendingBlock = false; return (Token) { TOK_ARROW, start, 2, lex->line, spaceBefore, isSpaceOrBoundary(*lex->cursor) }; }
      if (c == '?' && next == '.') { lex->cursor += 2; lex->pendingBlock = false; return (Token) { TOK_QMARK_DOT, start, 2, lex->line, spaceBefore, isSpaceOrBoundary(*lex->cursor) }; }
      if (c == '?' && next == '?') { lex->cursor += 2; lex->pendingBlock = false; return (Token) { TOK_QMARK_QMARK, start, 2, lex->line, spaceBefore, isSpaceOrBoundary(*lex->cursor) }; }

      if ((c == '=' || c == '!' || c == '<' || c == '>' || c == '+' || c == '-' || c == '*' || c == '/' || c == '&' || c == '|') &&
         (next == '=' || (c == '+' && next == '+') || (c == '-' && next == '-') || (c == '&' && next == '&') || (c == '|' && next == '|') || (c == '<' && next == '<') || (c == '>' && next == '>'))) {
         lex->cursor += 2;
         lex->pendingBlock = false;
         return (Token) { TOK_OP, start, 2, lex->line, spaceBefore, isSpaceOrBoundary(*lex->cursor) };
      }

      // 11. Single-character Tokens
      lex->cursor += 1;
      lex->pendingBlock = false;
      TokenType kind = TOK_OP;
      switch (c) {
      case '(': lex->parenDepth += 1; kind = TOK_LPAREN;   break;
      case ')': if (lex->parenDepth > 0) lex->parenDepth -= 1; kind = TOK_RPAREN;   break;

      case '[': lex->parenDepth += 1; kind = TOK_LBRACKET; break;
      case ']': if (lex->parenDepth > 0) lex->parenDepth -= 1; kind = TOK_RBRACKET; break;

      case '{': lex->pendingBlock = true; kind = TOK_LBRACE;   break;
      case '}': kind = TOK_RBRACE;   break;

      case ':': lex->pendingBlock = true; kind = TOK_COLON;    break;
      case ';': kind = TOK_SEMI;     break;
      case ',': kind = TOK_COMMA;    break;
      case '.': kind = TOK_DOT;      break;
      case '>': kind = TOK_GT;       break;
      case '<': kind = TOK_LT;       break;
      case '*': kind = TOK_STAR;     break;
      case '&': kind = TOK_AMP;      break;
      case '=': kind = TOK_ASSIGN;   break;
      }
      return (Token) { kind, start, 1, lex->line, spaceBefore, isSpaceOrBoundary(*lex->cursor) };
   }
}

TokenList tokenize(const char* bufferStart) {
   Lexer lex = {
      .cursor = bufferStart,
      .line = 1,
      .indentWidth = 0,
      .indentLevel = 0,
      .pendingBlock = false,
      .pendingDedents = 0,
      .parenDepth = 0,
      .atLineStart = true
   };

   TokenList list = { 0 };
   while (true) {
      Token tok = nextToken(&lex);
      addToken(&list, tok);
      if (tok.type == TOK_EOF) break;
   }
   return list;
}

static bool isStatementBoundary(TokenType type) {
   return type == TOK_NEWLINE ||
      type == TOK_INDENT ||
      type == TOK_DEDENT ||
      type == TOK_EOF ||
      type == TOK_DOC_COMMENT ||
      type == TOK_COLON ||
      type == TOK_SEMI ||
      type == TOK_LBRACE ||
      type == TOK_RBRACE;
}

static bool isControlKeyword(TokenType type) {
   return type == TOK_KW_IF ||
      type == TOK_KW_ELSE ||
      type == TOK_KW_FOR ||
      type == TOK_KW_WHILE ||
      type == TOK_KW_SWITCH ||
      type == TOK_KW_RETURN ||
      type == TOK_KW_DEFER;
}

static int findMatchingCloseParen(const TokenList* list, int openParenIndex) {
   int depth = 1;
   int index = openParenIndex + 1;
   while (index < list->count) {
      TokenType type = list->items[index].type;
      if (type == TOK_LPAREN) {
         depth += 1;
      }
      else if (type == TOK_RPAREN) {
         depth -= 1;
         if (depth == 0) {
            return index;
         }
      }
      index += 1;
   }
   return -1;
}

static int findMatchingOpenBracket(const TokenList* list, int closeIndex) {
   int depth = 1;
   int index = closeIndex - 1;
   while (index >= 0) {
      TokenType type = list->items[index].type;
      if (type == TOK_RPAREN || type == TOK_RBRACKET) {
         depth += 1;
      }
      else if (type == TOK_LPAREN || type == TOK_LBRACKET) {
         depth -= 1;
         if (depth == 0) {
            return index;
         }
      }
      index -= 1;
   }
   return -1;
}

// Detects UFCS method declarations like:
//   void Player.move(int x):
//   void >Player.move(int x):
//   char* Player*.getName():
static bool tryRewriteUFCSDeclaration(const TokenList* input, int dotIndex, TokenList* out, bool* nextArgNeedsSpace) {
   int openParenIndex = dotIndex + 2;
   int closeParenIndex = findMatchingCloseParen(input, openParenIndex);
   if (closeParenIndex < 0) return false;

   // After ')', a declaration must be followed by ':', '{', or ';'
   int afterParenIndex = closeParenIndex + 1;
   while (afterParenIndex < input->count &&
      (input->items[afterParenIndex].type == TOK_NEWLINE ||
         input->items[afterParenIndex].type == TOK_DOC_COMMENT)) {
      afterParenIndex += 1;
   }
   if (afterParenIndex >= input->count) return false;

   TokenType afterType = input->items[afterParenIndex].type;
   if (afterType != TOK_COLON && afterType != TOK_LBRACE && afterType != TOK_SEMI) {
      return false;
   }

   // Locate receiver tokens at the end of 'out' (e.g. Player, >Player, or Player*)
   int recvEnd = out->count - 1;
   if (recvEnd < 1) return false;

   bool hasTrailingStar = false;
   bool hasLeadingTransparentPtr = false;
   int recvIdentIndex = recvEnd;

   if (out->items[recvIdentIndex].type == TOK_STAR) {
      hasTrailingStar = true;
      recvIdentIndex -= 1;
   }
   if (recvIdentIndex < 1 || out->items[recvIdentIndex].type != TOK_IDENT) {
      return false;
   }

   int recvStart = recvIdentIndex;
   if (recvStart > 0 && out->items[recvStart - 1].type == TOK_GT) {
      hasLeadingTransparentPtr = true;
      recvStart -= 1;
   }

   // Verify there is at least one return-type token before the receiver on this line
   int checkIndex = recvStart - 1;
   bool foundReturnType = false;
   while (checkIndex >= 0) {
      TokenType type = out->items[checkIndex].type;
      if (isStatementBoundary(type) || type == TOK_KW_EXPORT) {
         break;
      }
      if (isControlKeyword(type) || type == TOK_ASSIGN || type == TOK_LPAREN || type == TOK_COMMA) {
         return false;
      }
      if (type == TOK_IDENT || type == TOK_STAR || type == TOK_GT || type == TOK_LT) {
         foundReturnType = true;
      }
      checkIndex -= 1;
   }
   if (!foundReturnType) return false;

   Token receiverIdent = out->items[recvIdentIndex];
   Token fnNameToken = input->items[dotIndex + 1];
   Token openParenToken = input->items[openParenIndex];

   // Pop receiver tokens from 'out'
   out->count = recvStart;

   // Emit: <fnName>(<ReceiverType>[*] self[, ...])
   fnNameToken.spaceBefore = true;
   addToken(out, fnNameToken);

   openParenToken.spaceBefore = false;
   addToken(out, openParenToken);

   receiverIdent.spaceBefore = false;
   addToken(out, receiverIdent);

   if (hasTrailingStar || hasLeadingTransparentPtr) {
      Token starTok = makeSyntheticToken(TOK_STAR, "*", receiverIdent.line, false, false);
      addToken(out, starTok);
   }

   Token selfTok = makeSyntheticToken(TOK_IDENT, "self", receiverIdent.line, true, false);
   addToken(out, selfTok);

   bool hasExistingParams = (openParenIndex + 1 < input->count) &&
      (input->items[openParenIndex + 1].type != TOK_RPAREN);
   if (hasExistingParams) {
      Token commaTok = makeSyntheticToken(TOK_COMMA, ",", receiverIdent.line, false, true);
      addToken(out, commaTok);
      *nextArgNeedsSpace = true;
   }

   return true;
}

// Walks backward in 'out' from just before '.' to find the start of the receiver expression
static int findCallTargetStart(const TokenList* out) {
   int pos = out->count - 1;

   while (pos >= 0) {
      TokenType type = out->items[pos].type;

      if (type == TOK_RPAREN || type == TOK_RBRACKET) {
         int openIndex = findMatchingOpenBracket(out, pos);
         if (openIndex < 0) {
            return pos + 1;
         }
         // Stop if '(' belonged to 'if (...)' or 'while (...)' right before the target
         if (type == TOK_RPAREN && openIndex > 0 && isControlKeyword(out->items[openIndex - 1].type)) {
            return pos + 1;
         }
         pos = openIndex - 1;
         continue;
      }

      if (type == TOK_IDENT ||
         type == TOK_NUMBER ||
         type == TOK_STRING ||
         type == TOK_CHAR ||
         type == TOK_DOT ||
         type == TOK_ARROW) {
         pos -= 1;
         continue;
      }

      // Allow unary prefix '*', '&', or '>' at the start of a receiver (e.g. >player.move())
      if (type == TOK_STAR || type == TOK_AMP || type == TOK_GT) {
         if (pos == 0) {
            pos -= 1;
            continue;
         }
         TokenType prevType = out->items[pos - 1].type;
         if (isStatementBoundary(prevType) ||
            isControlKeyword(prevType) ||
            prevType == TOK_LPAREN ||
            prevType == TOK_LBRACKET ||
            prevType == TOK_COMMA ||
            prevType == TOK_ASSIGN ||
            prevType == TOK_OP) {
            pos -= 1;
            continue;
         }
      }

      break;
   }

   return pos + 1;
}

TokenList applyUFCS(const TokenList* input) {
   TokenList out = { 0 };
   bool nextArgNeedsSpace = false;

   for (int i = 0; i < input->count; i++) {
      Token tok = input->items[i];

      if (nextArgNeedsSpace) {
         tok.spaceBefore = true;
         nextArgNeedsSpace = false;
      }

      // Check for pattern: '.' followed by IDENT followed by '('
      bool isUFCSPattern = (tok.type == TOK_DOT) &&
         (i + 2 < input->count) &&
         (input->items[i + 1].type == TOK_IDENT) &&
         (input->items[i + 2].type == TOK_LPAREN);

      if (isUFCSPattern) {
         if (tryRewriteUFCSDeclaration(input, i, &out, &nextArgNeedsSpace)) {
            i += 2;
            continue;
         }

         int targetStart = findCallTargetStart(&out);
         int targetCount = out.count - targetStart;

         if (targetCount > 0) {
            Token* targetSlice = malloc(sizeof(Token) * (size_t)targetCount);
            if (targetSlice == NULL) {
               fprintf(stderr, "Out of memory during UFCS rewrite!\n");
               exit(1);
            }
            memcpy(targetSlice, &out.items[targetStart], sizeof(Token) * (size_t)targetCount);

            bool outerSpaceBefore = targetSlice[0].spaceBefore;
            targetSlice[0].spaceBefore = false;

            // Remove receiver expression from 'out'
            out.count = targetStart;

            // Emit: <fnName>(<targetSlice>[, ...])
            Token fnNameToken = input->items[i + 1];
            Token openParenToken = input->items[i + 2];

            fnNameToken.spaceBefore = outerSpaceBefore;
            addToken(&out, fnNameToken);

            openParenToken.spaceBefore = false;
            addToken(&out, openParenToken);

            for (int t = 0; t < targetCount; t++) {
               addToken(&out, targetSlice[t]);
            }
            free(targetSlice);

            bool hasExistingArgs = (i + 3 < input->count) &&
               (input->items[i + 3].type != TOK_RPAREN);
            if (hasExistingArgs) {
               Token commaTok = makeSyntheticToken(TOK_COMMA, ",", tok.line, false, true);
               addToken(&out, commaTok);
               nextArgNeedsSpace = true;
            }

            i += 2;
            continue;
         }
      }

      addToken(&out, tok);
   }

   return out;
}

const char* tokenTypeName(TokenType type) {
   switch (type) {
   case TOK_EOF: return "EOF";           case TOK_NEWLINE: return "NEWLINE";
   case TOK_INDENT: return "INDENT";     case TOK_DEDENT: return "DEDENT";
   case TOK_DOC_COMMENT: return "DOC";   case TOK_IDENT: return "IDENT";
   case TOK_NUMBER: return "NUMBER";     case TOK_STRING: return "STRING";
   case TOK_CHAR: return "CHAR";         case TOK_KW_FEAT: return "KW_FEAT";
   case TOK_KW_EXPORT: return "KW_EXP";  case TOK_KW_DEFER: return "KW_DEFER";
   case TOK_KW_STRUCT: return "STRUCT";  case TOK_KW_ENUM: return "ENUM";
   case TOK_KW_UNION: return "UNION";    case TOK_KW_TYPEDEF: return "TYPEDEF";
   case TOK_KW_IF: return "IF";          case TOK_KW_ELSE: return "ELSE";
   case TOK_KW_FOR: return "FOR";        case TOK_KW_WHILE: return "WHILE";
   case TOK_KW_SWITCH: return "SWITCH";  case TOK_KW_RETURN: return "RETURN";
   case TOK_LPAREN: return "(";          case TOK_RPAREN: return ")";
   case TOK_LBRACKET: return "[";        case TOK_RBRACKET: return "]";
   case TOK_LBRACE: return "{";          case TOK_RBRACE: return "}";
   case TOK_COLON: return ":";           case TOK_DOUBLE_COLON: return "::";
   case TOK_SEMI: return ";";            case TOK_COMMA: return ",";
   case TOK_DOT: return ".";             case TOK_ARROW: return "->";
   case TOK_QMARK_DOT: return "?.";      case TOK_QMARK_QMARK: return "??";
   case TOK_GT: return ">";              case TOK_LT: return "<";
   case TOK_STAR: return "*";            case TOK_AMP: return "&";
   case TOK_ASSIGN: return "=";          case TOK_OP: return "OP";
   }
   return "?";
}

void printTokens(const TokenList* list) {
   for (int i = 0; i < list->count; i++) {
      Token t = list->items[i];
      if (t.type == TOK_NEWLINE || t.type == TOK_INDENT || t.type == TOK_DEDENT || t.type == TOK_EOF) {
         printf("L%-3d | %-8s\n", t.line, tokenTypeName(t.type));
      }
      else {
         printf("L%-3d | %-8s | %.*s\n", t.line, tokenTypeName(t.type), t.length, t.start);
      }
   }
}

static bool isContinuationOp(Token tok) {
   if (tok.type == TOK_COMMA || tok.type == TOK_ASSIGN) return true;
   if (tok.type == TOK_GT || tok.type == TOK_LT || tok.type == TOK_STAR || tok.type == TOK_AMP) {
      return true;
   }
   if (tok.type != TOK_OP) return false;
   return strchr("+-/%!|&^?", tok.start[0]) != NULL;
}

static void printIndent(FILE* out, int level) {
   for (int s = 0; s < level * 3; s++) {
      fputc(' ', out);
   }
}

void emitC(const TokenList* tokens, FILE* out) {
   bool wrapCondition = false;
   bool suppressNextSpace = false;
   int outIndent = 0;
   bool atLineStart = true;
   bool oneLineBlock = false;
   bool blockIsBrace[128] = { false }; // false = opened by ':', true = opened by '{'
   int blockTop = 0;

   for (int i = 0; i < tokens->count; i++) {
      Token tok = tokens->items[i];
      Token next = (i + 1 < tokens->count) ? tokens->items[i + 1] : tok;

      if (tok.type == TOK_EOF) break;

      // 1. Colon starts a block: either multi-line (:\n   ...) or one-liner (: return x)
      if (tok.type == TOK_COLON) {
         if (wrapCondition) {
            fprintf(out, ")");
            wrapCondition = false;
         }

         if (next.type != TOK_NEWLINE) {
            fprintf(out, " {\n");
            outIndent += 1;
            atLineStart = true;
            oneLineBlock = true;
         }
         else {
            fprintf(out, " {");
            outIndent += 1;
            if (blockTop < 127) {
               blockTop += 1;
               blockIsBrace[blockTop] = false;
            }
         }
         continue;
      }

      // 2. Track explicit '{' and '}' so hybrid blocks don't emit duplicate braces
      if (tok.type == TOK_LBRACE) {
         if (wrapCondition) {
            fprintf(out, ")");
            wrapCondition = false;
         }
         if (atLineStart) {
            printIndent(out, outIndent);
            atLineStart = false;
         }
         else if (tok.spaceBefore && !suppressNextSpace) {
            fprintf(out, " ");
         }
         suppressNextSpace = false;

         fprintf(out, "{");
         outIndent += 1;
         if (blockTop < 127) {
            blockTop += 1;
            blockIsBrace[blockTop] = true;
         }
         continue;
      }

      if (tok.type == TOK_RBRACE) {
         if (outIndent > 0) {
            outIndent -= 1;
         }
         if (atLineStart) {
            printIndent(out, outIndent);
            atLineStart = false;
         }
         else if (tok.spaceBefore && !suppressNextSpace) {
            fprintf(out, " ");
         }
         suppressNextSpace = false;

         fprintf(out, "}");
         if (blockTop > 0 && blockIsBrace[blockTop]) {
            blockTop -= 1;
         }
         continue;
      }

      // 3. INDENT was already opened by ':' or '{'
      if (tok.type == TOK_INDENT) continue;

      // 4. DEDENT closes the matching ':' block
      if (tok.type == TOK_DEDENT) {
         if (blockTop > 0) {
            if (!blockIsBrace[blockTop]) {
               if (outIndent > 0) {
                  outIndent -= 1;
               }
               if (!atLineStart) {
                  fprintf(out, "\n");
               }
               printIndent(out, outIndent);
               fprintf(out, "}\n");
               atLineStart = true;
            }
            blockTop -= 1;
         }
         continue;
      }

      // 5. NEWLINE closes one-liners or inserts ';' at statement boundaries
      if (tok.type == TOK_NEWLINE) {
         if (oneLineBlock) {
            fprintf(out, ";\n");
            if (outIndent > 0) {
               outIndent -= 1;
            }
            printIndent(out, outIndent);
            fprintf(out, "}\n");
            atLineStart = true;
            oneLineBlock = false;
            continue;
         }

         Token prev = (i > 0) ? tokens->items[i - 1] : tok;
         bool skipSemi = (prev.type == TOK_COLON ||
            prev.type == TOK_LBRACE ||
            prev.type == TOK_RBRACE ||
            prev.type == TOK_NEWLINE ||
            prev.type == TOK_DOC_COMMENT ||
            isContinuationOp(prev) ||
            next.type == TOK_RBRACE);

         if (!skipSemi) {
            fprintf(out, ";");
         }
         fprintf(out, "\n");
         atLineStart = true;
         continue;
      }

      // 6. Emit the token's original slice (mapping 'null' -> 'NULL')
      if (atLineStart) {
         printIndent(out, outIndent);
         atLineStart = false;
      }
      else if (tok.spaceBefore && !suppressNextSpace) {
         fprintf(out, " ");
      }
      suppressNextSpace = false;

      if (tok.type == TOK_DOC_COMMENT) {
         fprintf(out, "%.*s\n", tok.length, tok.start);
         atLineStart = true;
      }
      else if (tok.type == TOK_IDENT && tok.length == 4 && memcmp(tok.start, "null", 4) == 0) {
         fprintf(out, "NULL");
      }
      else {
         fprintf(out, "%.*s", tok.length, tok.start);
      }

      // Auto-wrap unparenthesized conditions after if / while / switch
      if ((tok.type == TOK_KW_IF || tok.type == TOK_KW_WHILE || tok.type == TOK_KW_SWITCH) &&
         next.type != TOK_LPAREN) {
         fprintf(out, " (");
         wrapCondition = true;
         suppressNextSpace = true;
      }
   }
}

char* loadInFile(const char* fileAddress) {
   FILE* source = fopen(fileAddress, "rb");
   if (source == NULL) {
      perror(fileAddress);
      return NULL;
   }
   if (fseek(source, 0, SEEK_END) != 0) {
      fclose(source);
      return NULL;
   }
   long size = ftell(source);
   if (size < 0) {
      fclose(source);
      return NULL;
   }
   rewind(source);

   char* bufferResult = malloc((size_t)size + 1);
   if (bufferResult == NULL) {
      fclose(source);
      return NULL;
   }

   size_t bytesRead = fread(bufferResult, 1, (size_t)size, source);
   if (bytesRead != (size_t)size) {
      fclose(source);
      free(bufferResult);
      return NULL;
   }

   bufferResult[bytesRead] = '\0';
   fclose(source);
   return bufferResult;
}