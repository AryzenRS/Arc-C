#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
   // Layout & Comments
   TOK_EOF = 0,
   TOK_NEWLINE,
   TOK_INDENT,
   TOK_DEDENT,
   TOK_DOC,

   // Opaque C Passthrough
   TOK_WORD,      // Identifiers + plain C keywords (int, struct, return, etc.)
   TOK_LIT,       // Numbers, "strings", and 'chars'
   TOK_SYM,       // Any punctuation or operator Arc-C does not transform

   // Arc-C Keywords & Sigils
   TOK_IF_WHILE,  // if, while, switch
   TOK_NULL,      // null -> NULL
   TOK_LPAREN,    // (
   TOK_RPAREN,    // )
   TOK_LBRACKET,  // [
   TOK_RBRACKET,  // ]
   TOK_LBRACE,    // {
   TOK_RBRACE,    // }
   TOK_COLON,     // :
   TOK_DOT,       // .
   TOK_COMMA,     // ,
   TOK_GT,        // >
   TOK_STAR,      // *
   TOK_AMP,       // &
   TOK_ASSIGN     // =
} TokenType;

typedef struct {
   TokenType type;
   const char* start;
   int length;
   int line;
   bool spaceBefore;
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

typedef struct {
   bool openedByColon;
   bool hadIndent;
   bool needsSemiAfter;
} BlockFrame;

// Forward declarations
char* loadInFile(const char* fileAddress);
TokenList tokenize(const char* bufferStart);
TokenList applyUFCS(const TokenList* input);
TokenList lowerStructure(const TokenList* input);
void emitC(const TokenList* tokens, FILE* out);

// ============================================================================
// MAIN PIPELINE
// ============================================================================

int main(int argc, char** argv) {
   if (argc < 2) {
      fprintf(stderr, "Usage: ARC-C <file.arcc>\n");
      return 1;
   }

   char* sourceBuffer = loadInFile(argv[1]);
   if (sourceBuffer == NULL) return 1;

   TokenList rawTokens = tokenize(sourceBuffer);
   TokenList ufcsTokens = applyUFCS(&rawTokens);
   TokenList cTokens = lowerStructure(&ufcsTokens);

   emitC(&cTokens, stdout);

   free(rawTokens.items);
   free(ufcsTokens.items);
   free(cTokens.items);
   free(sourceBuffer);
   return 0;
}

// ============================================================================
// TOKEN & CHARACTER HELPERS
// ============================================================================

static Token makeToken(TokenType type, const char* start, int length, int line, bool spaceBefore) {
   Token tok;
   tok.type = type;
   tok.start = start;
   tok.length = length;
   tok.line = line;
   tok.spaceBefore = spaceBefore;
   return tok;
}

static Token makeSynthetic(TokenType type, const char* text, int line, bool spaceBefore) {
   return makeToken(type, text, (int)strlen(text), line, spaceBefore);
}

static void pushToken(TokenList* list, Token tok) {
   if (list->count >= list->capacity) {
      list->capacity = (list->capacity == 0) ? 256 : list->capacity * 2;
      list->items = realloc(list->items, sizeof(Token) * (size_t)list->capacity);
      if (list->items == NULL) {
         fprintf(stderr, "Out of memory!\n");
         exit(1);
      }
   }
   list->items[list->count] = tok;
   list->count += 1;
}

static Token* copyTokenSlice(const Token* source, int count) {
   Token* copy = malloc(sizeof(Token) * (size_t)count);
   if (copy == NULL) {
      fprintf(stderr, "Out of memory!\n");
      exit(1);
   }
   memcpy(copy, source, sizeof(Token) * (size_t)count);
   return copy;
}

static bool isWordChar(char c) {
   bool isLower = (c >= 'a' && c <= 'z');
   bool isUpper = (c >= 'A' && c <= 'Z');
   bool isDigit = (c >= '0' && c <= '9');
   return isLower || isUpper || isDigit || c == '_';
}

static bool isDigitChar(char c) {
   return c >= '0' && c <= '9';
}

static bool isHorizontalSpace(char c) {
   return c == ' ' || c == '\t' || c == '\r';
}

// ============================================================================
// STAGE 1: LEXER (Text -> Raw TokenList)
// ============================================================================

static void lexError(int line, const char* message) {
   fprintf(stderr, "Line %d: %s\n", line, message);
   exit(1);
}

static void skipLine(Lexer* lex) {
   while (*lex->cursor != '\n' && *lex->cursor != '\0') {
      lex->cursor += 1;
   }
}

static void skipBlockComment(Lexer* lex) {
   lex->cursor += 2;
   while (*lex->cursor != '\0') {
      if (lex->cursor[0] == '*' && lex->cursor[1] == '/') {
         lex->cursor += 2;
         return;
      }
      if (*lex->cursor == '\n') lex->line += 1;
      lex->cursor += 1;
   }
}

static int countLeadingSpaces(Lexer* lex) {
   int spaces = 0;
   while (isHorizontalSpace(*lex->cursor)) {
      if (*lex->cursor == '\t') lexError(lex->line, "Tabs are not allowed for indentation.");
      if (*lex->cursor == ' ') spaces += 1;
      lex->cursor += 1;
   }
   return spaces;
}

static bool tryEmitIndentToken(Lexer* lex, Token* outToken) {
   while (lex->atLineStart) {
      int spaces = countLeadingSpaces(lex);

      // Ignore empty lines and regular '//' comment lines
      if (*lex->cursor == '\n') {
         lex->cursor += 1;
         lex->line += 1;
         continue;
      }
      if (lex->cursor[0] == '/' && lex->cursor[1] == '/' && lex->cursor[2] != '/') {
         skipLine(lex);
         continue;
      }

      lex->atLineStart = false;
      if (*lex->cursor == '\0' || lex->parenDepth > 0) return false;

      int currentIndent = lex->indentLevel * lex->indentWidth;

      if (spaces > currentIndent) {
         if (!lex->pendingBlock) return false;
         lex->pendingBlock = false;

         if (lex->indentWidth == 0) {
            if (spaces < 2) lexError(lex->line, "Indentation must be at least 2 spaces.");
            lex->indentWidth = spaces;
         }
         if (spaces != currentIndent + lex->indentWidth) {
            lexError(lex->line, "Inconsistent indentation width.");
         }

         lex->indentLevel += 1;
         *outToken = makeToken(TOK_INDENT, lex->cursor, 0, lex->line, false);
         return true;
      }

      lex->pendingBlock = false;
      if (spaces < currentIndent) {
         if (lex->indentWidth == 0 || spaces % lex->indentWidth != 0) {
            lexError(lex->line, "Inconsistent dedent width.");
         }
         int targetLevel = spaces / lex->indentWidth;
         lex->pendingDedents = lex->indentLevel - targetLevel;
         lex->indentLevel = targetLevel;

         if (lex->pendingDedents > 0) {
            lex->pendingDedents -= 1;
            *outToken = makeToken(TOK_DEDENT, lex->cursor, 0, lex->line, false);
            return true;
         }
      }
   }
   return false;
}

static TokenType classifyWord(const char* start, int length) {
   if (length == 2 && memcmp(start, "if", 2) == 0) return TOK_IF_WHILE;
   if (length == 5 && memcmp(start, "while", 5) == 0) return TOK_IF_WHILE;
   if (length == 6 && memcmp(start, "switch", 6) == 0) return TOK_IF_WHILE;
   if (length == 4 && memcmp(start, "null", 4) == 0) return TOK_NULL;
   return TOK_WORD;
}

static Token scanNumber(Lexer* lex, bool spaceBefore) {
   const char* start = lex->cursor;
   while (isWordChar(*lex->cursor) || *lex->cursor == '.') {
      lex->cursor += 1;
   }
   lex->pendingBlock = false;
   return makeToken(TOK_LIT, start, (int)(lex->cursor - start), lex->line, spaceBefore);
}

static Token scanWord(Lexer* lex, bool spaceBefore) {
   const char* start = lex->cursor;
   while (isWordChar(*lex->cursor)) {
      lex->cursor += 1;
   }
   int length = (int)(lex->cursor - start);
   lex->pendingBlock = false;
   return makeToken(classifyWord(start, length), start, length, lex->line, spaceBefore);
}

static Token scanQuotedLiteral(Lexer* lex, bool spaceBefore) {
   const char* start = lex->cursor;
   char quote = *lex->cursor;
   lex->cursor += 1;

   while (*lex->cursor != '\0' && *lex->cursor != quote) {
      if (*lex->cursor == '\\' && lex->cursor[1] != '\0') lex->cursor += 1;
      if (*lex->cursor == '\n') lex->line += 1;
      lex->cursor += 1;
   }
   if (*lex->cursor == quote) lex->cursor += 1;

   lex->pendingBlock = false;
   return makeToken(TOK_LIT, start, (int)(lex->cursor - start), lex->line, spaceBefore);
}

static Token scanSymbol(Lexer* lex, bool spaceBefore) {
   const char* start = lex->cursor;
   char c = start[0];
   char next = start[1];

   // Keep '::', '->', '>=', and '>>' intact so they never trigger ':' or '>' rules
   if ((c == ':' && next == ':') || (c == '-' && next == '>') ||
      (c == '>' && (next == '=' || next == '>'))) {
      lex->cursor += 2;
      lex->pendingBlock = false;
      return makeToken(TOK_SYM, start, 2, lex->line, spaceBefore);
   }

   lex->cursor += 1;
   lex->pendingBlock = false;
   TokenType kind = TOK_SYM;

   switch (c) {
   case '(': lex->parenDepth += 1; kind = TOK_LPAREN; break;
   case ')': if (lex->parenDepth > 0) lex->parenDepth -= 1; kind = TOK_RPAREN; break;
   case '[': lex->parenDepth += 1; kind = TOK_LBRACKET; break;
   case ']': if (lex->parenDepth > 0) lex->parenDepth -= 1; kind = TOK_RBRACKET; break;
   case '{': lex->pendingBlock = true; kind = TOK_LBRACE; break;
   case '}': kind = TOK_RBRACE; break;
   case ':': lex->pendingBlock = true; kind = TOK_COLON; break;
   case '.': kind = TOK_DOT; break;
   case ',': kind = TOK_COMMA; break;
   case '>': kind = TOK_GT; break;
   case '*': kind = TOK_STAR; break;
   case '&': kind = TOK_AMP; break;
   case '=': kind = TOK_ASSIGN; break;
   }

   return makeToken(kind, start, 1, lex->line, spaceBefore);
}

static Token nextToken(Lexer* lex) {
   while (true) {
      if (lex->pendingDedents > 0) {
         lex->pendingDedents -= 1;
         return makeToken(TOK_DEDENT, lex->cursor, 0, lex->line, false);
      }

      Token indentToken;
      if (tryEmitIndentToken(lex, &indentToken)) return indentToken;

      bool spaceBefore = false;
      while (isHorizontalSpace(*lex->cursor)) {
         spaceBefore = true;
         lex->cursor += 1;
      }

      if (*lex->cursor == '\0') {
         if (lex->indentLevel > 0) {
            lex->indentLevel -= 1;
            return makeToken(TOK_DEDENT, lex->cursor, 0, lex->line, false);
         }
         return makeToken(TOK_EOF, lex->cursor, 0, lex->line, false);
      }

      if (*lex->cursor == '\n') {
         const char* start = lex->cursor;
         int tokLine = lex->line;
         lex->cursor += 1;
         lex->line += 1;
         lex->atLineStart = true;
         if (lex->parenDepth == 0) return makeToken(TOK_NEWLINE, start, 1, tokLine, spaceBefore);
         continue;
      }

      if (lex->cursor[0] == '/' && lex->cursor[1] == '/') {
         if (lex->cursor[2] == '/') {
            const char* start = lex->cursor;
            skipLine(lex);
            return makeToken(TOK_DOC, start, (int)(lex->cursor - start), lex->line, spaceBefore);
         }
         skipLine(lex);
         continue;
      }

      if (lex->cursor[0] == '/' && lex->cursor[1] == '*') {
         skipBlockComment(lex);
         continue;
      }

      char c = *lex->cursor;
      if (isDigitChar(c)) return scanNumber(lex, spaceBefore);
      if (isWordChar(c)) return scanWord(lex, spaceBefore);
      if (c == '"' || c == '\'') return scanQuotedLiteral(lex, spaceBefore);
      return scanSymbol(lex, spaceBefore);
   }
}

TokenList tokenize(const char* bufferStart) {
   Lexer lex = { .cursor = bufferStart, .line = 1, .atLineStart = true };
   TokenList list = { 0 };

   while (true) {
      Token currentToken = nextToken(&lex);
      pushToken(&list, currentToken);
      if (currentToken.type == TOK_EOF) break;
   }
   return list;
}

// ============================================================================
// STAGE 2: BLIND UFCS PASS (Declarations & Call Sites)
// ============================================================================

static bool isStatementBoundary(TokenType type) {
   return type == TOK_NEWLINE || type == TOK_INDENT || type == TOK_DEDENT ||
      type == TOK_EOF || type == TOK_DOC || type == TOK_COLON ||
      type == TOK_LBRACE || type == TOK_RBRACE || type == TOK_SYM;
}

static int findMatchingParen(const TokenList* list, int startIndex, int step) {
   int depth = 1;
   for (int i = startIndex + step; i >= 0 && i < list->count; i += step) {
      TokenType type = list->items[i].type;
      if (type == TOK_LPAREN || type == TOK_LBRACKET) depth += step;
      else if (type == TOK_RPAREN || type == TOK_RBRACKET) depth -= step;
      if (depth == 0) return i;
   }
   return -1;
}

static bool hasMoreArguments(const TokenList* list, int openParenIndex) {
   return (openParenIndex + 1 < list->count) && (list->items[openParenIndex + 1].type != TOK_RPAREN);
}

static bool tryRewriteUFCSDecl(const TokenList* input, int dotIndex, TokenList* out, bool* needArgSpace) {
   int openParen = dotIndex + 2;
   int closeParen = findMatchingParen(input, openParen, 1);
   if (closeParen < 0) return false;

   int afterParen = closeParen + 1;
   while (afterParen < input->count &&
      (input->items[afterParen].type == TOK_NEWLINE || input->items[afterParen].type == TOK_DOC)) {
      afterParen += 1;
   }
   if (afterParen >= input->count) return false;
   if (input->items[afterParen].type != TOK_COLON && input->items[afterParen].type != TOK_LBRACE) {
      return false;
   }

   int receiverIdentIndex = out->count - 1;
   bool isPointer = false;
   if (receiverIdentIndex >= 1 && out->items[receiverIdentIndex].type == TOK_STAR) {
      isPointer = true;
      receiverIdentIndex -= 1;
   }
   if (receiverIdentIndex < 1 || out->items[receiverIdentIndex].type != TOK_WORD) return false;

   int receiverStart = receiverIdentIndex;
   if (receiverStart > 0 && out->items[receiverStart - 1].type == TOK_GT) {
      isPointer = true;
      receiverStart -= 1;
   }

   bool hasReturnType = false;
   for (int i = receiverStart - 1; i >= 0; i--) {
      TokenType type = out->items[i].type;
      if (isStatementBoundary(type)) break;
      if (type == TOK_IF_WHILE || type == TOK_ASSIGN || type == TOK_LPAREN || type == TOK_COMMA) {
         return false;
      }
      if (type == TOK_WORD || type == TOK_STAR || type == TOK_GT) hasReturnType = true;
   }
   if (!hasReturnType) return false;

   Token receiver = out->items[receiverIdentIndex];
   Token fnName = input->items[dotIndex + 1];
   Token openParenTok = input->items[openParen];
   out->count = receiverStart;

   fnName.spaceBefore = true;
   pushToken(out, fnName);

   openParenTok.spaceBefore = false;
   pushToken(out, openParenTok);

   receiver.spaceBefore = false;
   pushToken(out, receiver);

   if (isPointer) pushToken(out, makeSynthetic(TOK_STAR, "*", receiver.line, false));
   pushToken(out, makeSynthetic(TOK_WORD, "self", receiver.line, true));

   if (hasMoreArguments(input, openParen)) {
      pushToken(out, makeSynthetic(TOK_COMMA, ",", receiver.line, false));
      *needArgSpace = true;
   }
   return true;
}

static int findCallTargetStart(const TokenList* out) {
   int pos = out->count - 1;
   while (pos >= 0) {
      TokenType type = out->items[pos].type;

      if (type == TOK_RPAREN || type == TOK_RBRACKET) {
         int openIndex = findMatchingParen(out, pos, -1);
         if (openIndex < 0) return pos + 1;
         if (type == TOK_RPAREN && openIndex > 0 && out->items[openIndex - 1].type == TOK_IF_WHILE) {
            return pos + 1;
         }
         pos = openIndex - 1;
         continue;
      }

      if (type == TOK_WORD || type == TOK_LIT || type == TOK_DOT) {
         pos -= 1;
         continue;
      }

      if (type == TOK_SYM && out->items[pos].length == 2 && memcmp(out->items[pos].start, "->", 2) == 0) {
         pos -= 1;
         continue;
      }

      if (type == TOK_STAR || type == TOK_AMP || type == TOK_GT) {
         if (pos == 0) {
            pos -= 1;
            continue;
         }
         TokenType prevType = out->items[pos - 1].type;
         if (isStatementBoundary(prevType) || prevType == TOK_IF_WHILE ||
            prevType == TOK_LPAREN || prevType == TOK_COMMA || prevType == TOK_ASSIGN) {
            pos -= 1;
            continue;
         }
      }

      break;
   }
   return pos + 1;
}

static void emitUFCSCall(TokenList* out, const TokenList* input, int dotIndex, int targetStart, bool* needArgSpace) {
   int targetCount = out->count - targetStart;
   Token* targetSlice = copyTokenSlice(&out->items[targetStart], targetCount);

   bool outerSpaceBefore = targetSlice[0].spaceBefore;
   targetSlice[0].spaceBefore = false;
   out->count = targetStart;

   Token fnName = input->items[dotIndex + 1];
   Token openParen = input->items[dotIndex + 2];
   fnName.spaceBefore = outerSpaceBefore;
   openParen.spaceBefore = false;

   pushToken(out, fnName);
   pushToken(out, openParen);
   for (int i = 0; i < targetCount; i++) {
      pushToken(out, targetSlice[i]);
   }
   free(targetSlice);

   if (hasMoreArguments(input, dotIndex + 2)) {
      pushToken(out, makeSynthetic(TOK_COMMA, ",", input->items[dotIndex].line, false));
      *needArgSpace = true;
   }
}

TokenList applyUFCS(const TokenList* input) {
   TokenList out = { 0 };
   bool needArgSpace = false;

   for (int i = 0; i < input->count; i++) {
      Token currentToken = input->items[i];
      if (needArgSpace) {
         currentToken.spaceBefore = true;
         needArgSpace = false;
      }

      bool isUFCSPattern = (currentToken.type == TOK_DOT) &&
         (i + 2 < input->count) &&
         (input->items[i + 1].type == TOK_WORD) &&
         (input->items[i + 2].type == TOK_LPAREN);

      if (isUFCSPattern) {
         if (tryRewriteUFCSDecl(input, i, &out, &needArgSpace)) {
            i += 2;
            continue;
         }

         int targetStart = findCallTargetStart(&out);
         if (targetStart < out.count) {
            emitUFCSCall(&out, input, i, targetStart, &needArgSpace);
            i += 2;
            continue;
         }
      }

      pushToken(&out, currentToken);
   }
   return out;
}

// ============================================================================
// STAGE 3: STRUCTURE LOWERING (Braces, Conditions, Semicolons, null -> NULL)
// ============================================================================

static bool isLineContinuation(Token tok) {
   if (tok.type == TOK_COMMA || tok.type == TOK_ASSIGN || tok.type == TOK_GT ||
      tok.type == TOK_STAR || tok.type == TOK_AMP) {
      return true;
   }
   return tok.type == TOK_SYM && strchr("+-/%!|&^?<", tok.start[0]) != NULL;
}

static bool shouldSkipSemicolon(bool justClosedBlock, Token prev, Token next) {
   return justClosedBlock || prev.type == TOK_COLON || prev.type == TOK_LBRACE ||
      prev.type == TOK_NEWLINE || prev.type == TOK_DOC ||
      isLineContinuation(prev) || next.type == TOK_RBRACE;
}

TokenList lowerStructure(const TokenList* input) {
   TokenList out = { 0 };
   BlockFrame blocks[128] = { 0 };
   int blockTop = 0;
   bool wrapCondition = false;
   bool suppressNextSpace = false;
   bool inOneLiner = false;
   bool justClosedBlock = false;

   for (int i = 0; i < input->count; i++) {
      Token currentToken = input->items[i];
      if (currentToken.type == TOK_EOF) break;

      Token prev = (i > 0) ? input->items[i - 1] : currentToken;
      Token next = (i + 1 < input->count) ? input->items[i + 1] : currentToken;

      if (suppressNextSpace) {
         currentToken.spaceBefore = false;
         suppressNextSpace = false;
      }

      if (currentToken.type == TOK_COLON) {
         if (wrapCondition) {
            pushToken(&out, makeSynthetic(TOK_RPAREN, ")", currentToken.line, false));
            wrapCondition = false;
         }
         pushToken(&out, makeSynthetic(TOK_LBRACE, "{", currentToken.line, true));

         if (next.type != TOK_NEWLINE) {
            pushToken(&out, makeSynthetic(TOK_NEWLINE, "\n", currentToken.line, false));
            inOneLiner = true;
         }
         else {
            Token afterNewline = (i + 2 < input->count) ? input->items[i + 2] : currentToken;
            if (afterNewline.type != TOK_INDENT) {
               pushToken(&out, makeSynthetic(TOK_RBRACE, "}", currentToken.line, false));
               justClosedBlock = true;
            }
            else if (blockTop < 127) {
               blockTop += 1;
               blocks[blockTop] = (BlockFrame){ .openedByColon = true, .hadIndent = true, .needsSemiAfter = false };
            }
         }
         continue;
      }

      if (currentToken.type == TOK_LBRACE) {
         if (wrapCondition) {
            pushToken(&out, makeSynthetic(TOK_RPAREN, ")", currentToken.line, false));
            wrapCondition = false;
         }
         pushToken(&out, currentToken);
         if (blockTop < 127) {
            blockTop += 1;
            blocks[blockTop] = (BlockFrame){
               .openedByColon = false,
               .hadIndent = false,
               .needsSemiAfter = (prev.type == TOK_ASSIGN)
            };
         }
         continue;
      }

      if (currentToken.type == TOK_RBRACE) {
         pushToken(&out, currentToken);
         if (blockTop > 0 && !blocks[blockTop].openedByColon) {
            justClosedBlock = blocks[blockTop].hadIndent && !blocks[blockTop].needsSemiAfter;
            blockTop -= 1;
         }
         continue;
      }

      if (currentToken.type == TOK_INDENT) {
         if (blockTop > 0) blocks[blockTop].hadIndent = true;
         continue;
      }

      if (currentToken.type == TOK_DEDENT) {
         if (blockTop > 0 && blocks[blockTop].openedByColon) {
            pushToken(&out, makeSynthetic(TOK_RBRACE, "}", currentToken.line, false));
            pushToken(&out, makeSynthetic(TOK_NEWLINE, "\n", currentToken.line, false));
            blockTop -= 1;
         }
         continue;
      }

      if (currentToken.type == TOK_NEWLINE) {
         if (inOneLiner) {
            pushToken(&out, makeSynthetic(TOK_SYM, ";", currentToken.line, false));
            pushToken(&out, makeSynthetic(TOK_NEWLINE, "\n", currentToken.line, false));
            pushToken(&out, makeSynthetic(TOK_RBRACE, "}", currentToken.line, false));
            pushToken(&out, makeSynthetic(TOK_NEWLINE, "\n", currentToken.line, false));
            inOneLiner = false;
            continue;
         }

         if (!shouldSkipSemicolon(justClosedBlock, prev, next)) {
            pushToken(&out, makeSynthetic(TOK_SYM, ";", currentToken.line, false));
         }
         justClosedBlock = false;
         pushToken(&out, currentToken);
         continue;
      }

      justClosedBlock = false;

      if (currentToken.type == TOK_NULL) {
         pushToken(&out, makeSynthetic(TOK_WORD, "NULL", currentToken.line, currentToken.spaceBefore));
         continue;
      }

      pushToken(&out, currentToken);

      if (currentToken.type == TOK_IF_WHILE && next.type != TOK_LPAREN) {
         pushToken(&out, makeSynthetic(TOK_LPAREN, "(", currentToken.line, true));
         wrapCondition = true;
         suppressNextSpace = true;
      }
   }

   return out;
}

// ============================================================================
// STAGE 4: PRETTY-PRINT EMITTER (Zero Language Rules)
// ============================================================================

static void printIndentSpaces(FILE* out, int indentLevel) {
   for (int s = 0; s < indentLevel * 3; s++) {
      fputc(' ', out);
   }
}

void emitC(const TokenList* tokens, FILE* out) {
   int indentLevel = 0;
   bool atLineStart = true;

   for (int i = 0; i < tokens->count; i++) {
      Token currentToken = tokens->items[i];

      if (currentToken.type == TOK_RBRACE && indentLevel > 0) {
         indentLevel -= 1;
      }

      if (currentToken.type == TOK_NEWLINE) {
         fprintf(out, "\n");
         atLineStart = true;
         continue;
      }

      if (atLineStart) {
         printIndentSpaces(out, indentLevel);
         atLineStart = false;
      }
      else if (currentToken.spaceBefore) {
         fprintf(out, " ");
      }

      fprintf(out, "%.*s", currentToken.length, currentToken.start);

      if (currentToken.type == TOK_LBRACE) {
         indentLevel += 1;
      }
   }
}

// ============================================================================
// FILE I/O
// ============================================================================

char* loadInFile(const char* fileAddress) {
   FILE* sourceFile = fopen(fileAddress, "rb");
   if (sourceFile == NULL) {
      perror(fileAddress);
      return NULL;
   }

   fseek(sourceFile, 0, SEEK_END);
   long fileSize = ftell(sourceFile);
   if (fileSize < 0) {
      fclose(sourceFile);
      return NULL;
   }
   rewind(sourceFile);

   char* buffer = malloc((size_t)fileSize + 1);
   if (buffer == NULL) {
      fclose(sourceFile);
      return NULL;
   }

   size_t bytesRead = fread(buffer, 1, (size_t)fileSize, sourceFile);
   buffer[bytesRead] = '\0';
   fclose(sourceFile);
   return buffer;
}