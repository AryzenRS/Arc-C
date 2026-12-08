#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


typedef enum {
   TOK_EOF = 0,
   TOK_DOC_COMMENT,

   TOK_WORD,
   TOK_LITERAL,
   TOK_SYMBOL,

   TOK_KW_COND,
   TOK_KW_NULL,
   TOK_KW_FEAT,
   TOK_KW_EXPORT,
   TOK_KW_DEFER,
   TOK_KW_OVERLOAD,

   TOK_LPAREN,
   TOK_RPAREN,
   TOK_LBRACKET,
   TOK_RBRACKET,
   TOK_LBRACE,
   TOK_RBRACE,
   TOK_COLON,
   TOK_DOT,
   TOK_COMMA,
   TOK_GT,
   TOK_LT,
   TOK_STAR,
   TOK_AMP,
   TOK_ASSIGN,
} TokenType;

typedef struct {
   TokenType type;
   const char* start;
   int length;
   bool spaceBefore;
} Token;

typedef struct {
   int depth;
   int srcLine;
   bool isBlank;
   bool opensBlock;
   bool explicitBrace;
   Token* tokens;
   int count;
   int capacity;
} Line;

typedef struct {
   Line* items;
   int count;
   int capacity;
} LineList;

typedef struct {
   const char* cursor;
   int line;
   int indentWidth;
   int parenDepth;
} Lexer;

char* loadInFile(const char* fileAddress);
LineList tokenize(const char* bufferStart);
void transform(LineList* self);
void emitC(LineList* self, FILE* out);
void freeAll(LineList* self);


int main(int argc, char** argv) {
   if (argc < 2) {
      fprintf(stderr, "Usage: arcc <file.arcc>\n");
      return 1;
   }

   char* bufferStart = loadInFile(argv[1]);
   if (bufferStart == NULL) {
      fprintf(stderr, "Failed to load file: %s\n", argv[1]);
      return 1;
   }

   LineList lines = tokenize(bufferStart);
   transform((&lines));
   emitC((&lines), stdout);

   freeAll((&lines));
   free(bufferStart);
   return 0;
}


static Token makeToken(TokenType type, const char* start, int length, bool spaceBefore) {
   Token tok;
   tok.type = type;
   tok.start = start;
   tok.length = length;
   tok.spaceBefore = spaceBefore;
   return tok;
}

static Token makeSyntheticToken(TokenType type, const char* text, bool spaceBefore) {
   return makeToken(type, text, (int)strlen(text), spaceBefore);
}

static Line makeLine(int depth, int srcLine, bool isBlank) {
   Line line;
   line.depth = depth;
   line.srcLine = srcLine;
   line.isBlank = isBlank;
   line.opensBlock = false;
   line.explicitBrace = false;
   line.tokens = NULL;
   line.count = 0;
   line.capacity = 0;
   return line;
}

static bool sliceEquals(const char* start, int length, const char* word) {
   int wordLen = (int)strlen(word);
   return length == wordLen && memcmp(start, word, (size_t)wordLen) == 0;
}

static void addToken(Line* self, Token tok) {
   if (self->count >= self->capacity) {
      if (self->capacity == 0) {
         self->capacity = 16;
      }
      else {
         self->capacity = self->capacity * 2;
      }

      size_t bytes = sizeof(Token) * (size_t)self->capacity;
      self->tokens = realloc(self->tokens, bytes);
      if (self->tokens == NULL) {
         fprintf(stderr, "Out of memory growing line tokens.\n");
         exit(1);
      }
   }

   self->tokens[self->count] = tok;
   self->count += 1;
}

static void addLine(LineList* self, Line line) {
   if (self->count >= self->capacity) {
      if (self->capacity == 0) {
         self->capacity = 64;
      }
      else {
         self->capacity = self->capacity * 2;
      }

      size_t bytes = sizeof(Line) * (size_t)self->capacity;
      self->items = realloc(self->items, bytes);
      if (self->items == NULL) {
         fprintf(stderr, "Out of memory growing line list.\n");
         exit(1);
      }
   }

   self->items[self->count] = line;
   self->count += 1;
}

void freeAll(LineList* self) {
   for (int i = 0; i < self->count; i++) {
      free(self->items[i].tokens);
   }

   free(self->items);
   self->items = NULL;
   self->count = 0;
   self->capacity = 0;
}


static bool isAlpha(char c) {
   if (c >= 'a' && c <= 'z') {
      return true;
   }
   if (c >= 'A' && c <= 'Z') {
      return true;
   }
   return false;
}

static bool isDigit(char c) {
   return c >= '0' && c <= '9';
}

static bool isWordChar(char c) {
   return isAlpha(c) || isDigit(c) || c == '_';
}

static TokenType classifyWord(const char* start, int length) {
   if (sliceEquals(start, length, "if")) {
      return TOK_KW_COND;
   }
   if (sliceEquals(start, length, "while")) {
      return TOK_KW_COND;
   }
   if (sliceEquals(start, length, "switch")) {
      return TOK_KW_COND;
   }
   if (sliceEquals(start, length, "null")) {
      return TOK_KW_NULL;
   }
   if (sliceEquals(start, length, "feat")) {
      return TOK_KW_FEAT;
   }
   if (sliceEquals(start, length, "Feat")) {
      return TOK_KW_FEAT;
   }
   if (sliceEquals(start, length, "export")) {
      return TOK_KW_EXPORT;
   }
   if (sliceEquals(start, length, "defer")) {
      return TOK_KW_DEFER;
   }
   if (sliceEquals(start, length, "overload")) {
      return TOK_KW_OVERLOAD;
   }
   return TOK_WORD;
}

static Token nextTokenOnLine(Lexer* self, bool spaceBefore) {
   const char* start = self->cursor;
   char c = *self->cursor;

   /// Capture doc comments so they carry over to .c and .h
   if (c == '/' && self->cursor[1] == '/' && self->cursor[2] == '/') {
      while (*self->cursor != '\n' && *self->cursor != '\0') {
         self->cursor += 1;
      }
      int length = (int)(self->cursor - start);
      return makeToken(TOK_DOC_COMMENT, start, length, spaceBefore);
   }

   /// Words and Arc-C keywords
   if (isAlpha(c) || c == '_') {
      while (isWordChar(*self->cursor)) {
         self->cursor += 1;
      }
      int length = (int)(self->cursor - start);
      TokenType type = classifyWord(start, length);
      return makeToken(type, start, length, spaceBefore);
   }

   /// Numbers
   if (isDigit(c)) {
      while (isWordChar(*self->cursor) || *self->cursor == '.') {
         self->cursor += 1;
      }
      int length = (int)(self->cursor - start);
      return makeToken(TOK_LITERAL, start, length, spaceBefore);
   }

   /// String and char literals
   if (c == '"' || c == '\'') {
      char quote = c;
      self->cursor += 1;
      while (*self->cursor != '\0' && *self->cursor != quote) {
         if (*self->cursor == '\\' && self->cursor[1] != '\0') {
            self->cursor += 1;
         }
         if (*self->cursor == '\n') {
            self->line += 1;
         }
         self->cursor += 1;
      }

      if (*self->cursor == quote) {
         self->cursor += 1;
      }

      int length = (int)(self->cursor - start);
      return makeToken(TOK_LITERAL, start, length, spaceBefore);
   }

   /// Two-character symbols containing Arc-C sigils
   char next = self->cursor[1];
   if ((c == ':' && next == ':') || (c == '-' && next == '>') || (c == '>' && next == '=') || (c == '<' && next == '=') || (c == '>' && next == '>') || (c == '<' && next == '<')) {
      self->cursor += 2;
      return makeToken(TOK_SYMBOL, start, 2, spaceBefore);
   }

   /// Single-character delimiters, sigils, and generic C symbols
   self->cursor += 1;
   TokenType type = TOK_SYMBOL;

   if (c == '(') {
      self->parenDepth += 1;
      type = TOK_LPAREN;
   }
   else if (c == ')') {
      if (self->parenDepth > 0) {
         self->parenDepth -= 1;
      }
      type = TOK_RPAREN;
   }
   else if (c == '[') {
      self->parenDepth += 1;
      type = TOK_LBRACKET;
   }
   else if (c == ']') {
      if (self->parenDepth > 0) {
         self->parenDepth -= 1;
      }
      type = TOK_RBRACKET;
   }
   else if (c == '{') {
      type = TOK_LBRACE;
   }
   else if (c == '}') {
      type = TOK_RBRACE;
   }
   else if (c == ':') {
      type = TOK_COLON;
   }
   else if (c == '.') {
      type = TOK_DOT;
   }
   else if (c == ',') {
      type = TOK_COMMA;
   }
   else if (c == '>') {
      type = TOK_GT;
   }
   else if (c == '<') {
      type = TOK_LT;
   }
   else if (c == '*') {
      type = TOK_STAR;
   }
   else if (c == '&') {
      type = TOK_AMP;
   }
   else if (c == '=') {
      type = TOK_ASSIGN;
   }

   return makeToken(type, start, 1, spaceBefore);
}


static void skipHorizontalSpace(Lexer* self, bool* hadSpace) {
   while (*self->cursor == ' ' || *self->cursor == '\t' || *self->cursor == '\r') {
      if (hadSpace != NULL) {
         *hadSpace = true;
      }
      self->cursor += 1;
   }
}

static void skipBlockComment(Lexer* self) {
   self->cursor += 2;
   while (*self->cursor != '\0') {
      if (self->cursor[0] == '*' && self->cursor[1] == '/') {
         self->cursor += 2;
         return;
      }
      if (*self->cursor == '\n') {
         self->line += 1;
      }
      self->cursor += 1;
   }
}

static void finalizeAndStoreLine(LineList* list, Line line) {
   if (line.count > 0) {
      Token last = line.tokens[line.count - 1];
      if (last.type == TOK_COLON) {
         line.opensBlock = true;
         line.explicitBrace = false;
      }
      else if (last.type == TOK_LBRACE) {
         line.opensBlock = true;
         line.explicitBrace = true;
      }
   }

   addLine(list, line);
}

LineList tokenize(const char* bufferStart) {
   Lexer lex;
   lex.cursor = bufferStart;
   lex.line = 1;
   lex.indentWidth = 0;
   lex.parenDepth = 0;

   LineList list;
   list.items = NULL;
   list.count = 0;
   list.capacity = 0;

   while (*lex.cursor != '\0') {
      /// 1. Measure leading indentation
      int spaces = 0;
      while (*lex.cursor == ' ' || *lex.cursor == '\t' || *lex.cursor == '\r') {
         if (*lex.cursor == '\t') {
            fprintf(stderr, "Line %d: Tabs are not allowed; use spaces.\n", lex.line);
            exit(1);
         }
         if (*lex.cursor == ' ') {
            spaces += 1;
         }
         lex.cursor += 1;
      }

      /// 2. Preserve blank lines
      if (*lex.cursor == '\n') {
         Line blank = makeLine(0, lex.line, true);
         addLine((&list), blank);
         lex.cursor += 1;
         lex.line += 1;
         continue;
      }

      if (*lex.cursor == '\0') {
         break;
      }

      /// 3. Skip comment-only lines ('//' without '///')
      if (lex.cursor[0] == '/' && lex.cursor[1] == '/' && lex.cursor[2] != '/') {
         while (*lex.cursor != '\n' && *lex.cursor != '\0') {
            lex.cursor += 1;
         }
         if (*lex.cursor == '\n') {
            lex.cursor += 1;
            lex.line += 1;
         }
         continue;
      }

      /// 4. Lock indentWidth on first indented line and compute depth
      if (lex.indentWidth == 0 && spaces > 0) {
         if (spaces < 2) {
            fprintf(stderr, "Line %d: Indentation must be at least 2 spaces.\n", lex.line);
            exit(1);
         }
         lex.indentWidth = spaces;
      }

      if (lex.indentWidth > 0 && (spaces % lex.indentWidth) != 0) {
         fprintf(stderr, "Line %d: Inconsistent indentation (%d spaces).\n", lex.line, spaces);
         exit(1);
      }

      int lineDepth = 0;
      if (lex.indentWidth > 0) {
         lineDepth = spaces / lex.indentWidth;
      }

      Line current = makeLine(lineDepth, lex.line, false);

      /// 5. Scan tokens until logical end-of-line (staying on same Line while parenDepth > 0)
      bool firstTokenOnLine = true;
      while (*lex.cursor != '\0') {
         bool spaceBefore = false;
         skipHorizontalSpace((&lex), &spaceBefore);
         if (firstTokenOnLine) {
            spaceBefore = false;
         }

         if (*lex.cursor == '\0') {
            break;
         }

         if (*lex.cursor == '\n') {
            lex.cursor += 1;
            lex.line += 1;
            if (lex.parenDepth == 0) {
               break;
            }
            skipHorizontalSpace((&lex), NULL);
            spaceBefore = true;
            continue;
         }

         /// Inline '//' comment ends the line
         if (lex.cursor[0] == '/' && lex.cursor[1] == '/' && lex.cursor[2] != '/') {
            while (*lex.cursor != '\n' && *lex.cursor != '\0') {
               lex.cursor += 1;
            }
            if (*lex.cursor == '\n') {
               lex.cursor += 1;
               lex.line += 1;
            }
            break;
         }

         if (lex.cursor[0] == '/' && lex.cursor[1] == '*') {
            skipBlockComment((&lex));
            continue;
         }

         Token tok = nextTokenOnLine((&lex), spaceBefore);
         addToken((&current), tok);
         firstTokenOnLine = false;

         /// Split one-liners ('if x: return NULL') into header line + indented body line
         if (tok.type == TOK_COLON && lex.parenDepth == 0) {
            skipHorizontalSpace((&lex), NULL);
            bool hasTrailingComment = (lex.cursor[0] == '/' && lex.cursor[1] == '/' && lex.cursor[2] != '/');
            if (*lex.cursor != '\n' && *lex.cursor != '\0' && !hasTrailingComment) {
               current.opensBlock = true;
               addLine((&list), current);

               current = makeLine(current.depth + 1, lex.line, false);
               firstTokenOnLine = true;
            }
         }
      }

      if (current.count > 0) {
         finalizeAndStoreLine(&list, current);
      }
   }

   return list;
}


static bool isArrowToken(Token tok) {
   return tok.type == TOK_SYMBOL && tok.length == 2 && tok.start[0] == '-' && tok.start[1] == '>';
}

static bool isSemiToken(Token tok) {
   return tok.type == TOK_SYMBOL && tok.length == 1 && tok.start[0] == ';';
}

static bool isControlWord(Token tok) {
   if (tok.type == TOK_KW_COND || tok.type == TOK_KW_DEFER) {
      return true;
   }
   if (tok.type != TOK_WORD) {
      return false;
   }
   if (sliceEquals(tok.start, tok.length, "return")) {
      return true;
   }
   if (sliceEquals(tok.start, tok.length, "else")) {
      return true;
   }
   if (sliceEquals(tok.start, tok.length, "for")) {
      return true;
   }
   return false;
}

static bool isUFCSCallSite(Line* self, int index) {
   if (index + 2 >= self->count) {
      return false;
   }
   if (self->tokens[index].type != TOK_DOT) {
      return false;
   }
   if (self->tokens[index + 1].type != TOK_WORD) {
      return false;
   }
   return self->tokens[index + 2].type == TOK_LPAREN;
}

static bool hasArgsAfterOpenParen(Line* self, int openParenIndex) {
   if (openParenIndex + 1 >= self->count) {
      return false;
   }
   return self->tokens[openParenIndex + 1].type != TOK_RPAREN;
}

static int findMatchingCloseParen(Line* self, int openParenIndex) {
   int depth = 1;
   for (int i = openParenIndex + 1; i < self->count; i++) {
      TokenType type = self->tokens[i].type;
      if (type == TOK_LPAREN) {
         depth += 1;
      }
      else if (type == TOK_RPAREN) {
         depth -= 1;
         if (depth == 0) {
            return i;
         }
      }
   }

   return -1;
}

static int findMatchingOpenBracket(Line* self, int closeIndex) {
   int depth = 1;
   for (int i = closeIndex - 1; i >= 0; i--) {
      TokenType type = self->tokens[i].type;
      if (type == TOK_RPAREN || type == TOK_RBRACKET) {
         depth += 1;
      }
      else if (type == TOK_LPAREN || type == TOK_LBRACKET) {
         depth -= 1;
         if (depth == 0) {
            return i;
         }
      }
   }

   return -1;
}

static bool tryRewriteUFCSDecl(Line* self, int dotIndex, Line* out, bool* nextArgNeedsSpace) {
   int openParenIndex = dotIndex + 2;
   int closeParenIndex = findMatchingCloseParen(self, openParenIndex);
   if (closeParenIndex < 0) {
      return false;
   }

   int afterParenIndex = closeParenIndex + 1;
   if (afterParenIndex >= self->count) {
      return false;
   }

   Token afterTok = self->tokens[afterParenIndex];
   bool isHeaderEnd = (afterTok.type == TOK_COLON) || (afterTok.type == TOK_LBRACE) || isSemiToken(afterTok);
   if (!isHeaderEnd) {
      return false;
   }

   int recvIdentIndex = out->count - 1;
   if (recvIdentIndex < 1) {
      return false;
   }

   int starCount = 0;
   while (recvIdentIndex >= 1 && out->tokens[recvIdentIndex].type == TOK_STAR) {
      starCount += 1;
      recvIdentIndex -= 1;
   }

   if (recvIdentIndex < 1 || out->tokens[recvIdentIndex].type != TOK_WORD) {
      return false;
   }

   int recvStart = recvIdentIndex;
   if (recvStart > 0 && out->tokens[recvStart - 1].type == TOK_GT) {
      starCount += 1;
      recvStart -= 1;
   }

   bool foundReturnType = false;
   for (int i = recvStart - 1; i >= 0; i--) {
      Token tok = out->tokens[i];
      if (tok.type == TOK_KW_EXPORT) {
         break;
      }
      if (isControlWord(tok) || tok.type == TOK_ASSIGN || tok.type == TOK_LPAREN || tok.type == TOK_COMMA) {
         return false;
      }
      if (tok.type == TOK_WORD || tok.type == TOK_STAR || tok.type == TOK_GT || tok.type == TOK_LT) {
         foundReturnType = true;
      }
   }

   if (!foundReturnType) {
      return false;
   }

   Token receiverIdent = out->tokens[recvIdentIndex];
   Token fnNameToken = self->tokens[dotIndex + 1];
   Token openParenToken = self->tokens[openParenIndex];

   out->count = recvStart;

   fnNameToken.spaceBefore = true;
   addToken(out, fnNameToken);

   openParenToken.spaceBefore = false;
   addToken(out, openParenToken);

   receiverIdent.spaceBefore = false;
   addToken(out, receiverIdent);

   for (int s = 0; s < starCount; s++) {
      addToken(out, makeSyntheticToken(TOK_STAR, "*", false));
   }

   addToken(out, makeSyntheticToken(TOK_WORD, "self", true));

   if (hasArgsAfterOpenParen(self, openParenIndex)) {
      addToken(out, makeSyntheticToken(TOK_COMMA, ",", false));
      *nextArgNeedsSpace = true;
   }

   return true;
}

static int findCallTargetStart(Line* self) {
   int pos = self->count - 1;

   while (pos >= 0) {
      Token tok = self->tokens[pos];
      TokenType type = tok.type;

      if (type == TOK_RPAREN || type == TOK_RBRACKET) {
         int openIndex = findMatchingOpenBracket(self, pos);
         if (openIndex < 0) {
            return pos + 1;
         }
         if (type == TOK_RPAREN && openIndex > 0 && isControlWord(self->tokens[openIndex - 1])) {
            return pos + 1;
         }
         pos = openIndex - 1;
         continue;
      }

      if (type == TOK_WORD || type == TOK_LITERAL || type == TOK_DOT || isArrowToken(tok)) {
         pos -= 1;
         continue;
      }

      if (type == TOK_STAR || type == TOK_AMP || type == TOK_GT) {
         if (pos == 0) {
            pos -= 1;
            continue;
         }
         Token prev = self->tokens[pos - 1];
         TokenType prevType = prev.type;
         if (isControlWord(prev) || prevType == TOK_LPAREN || prevType == TOK_LBRACKET || prevType == TOK_COMMA || prevType == TOK_ASSIGN || prevType == TOK_SYMBOL) {
            pos -= 1;
            continue;
         }
      }

      break;
   }

   return pos + 1;
}

static void emitUFCSCall(Line* self, Line* srcLine, int dotIndex, int targetStart, bool* nextArgNeedsSpace) {
   int targetCount = self->count - targetStart;
   size_t sliceBytes = sizeof(Token) * (size_t)targetCount;
   Token* targetSlice = malloc(sliceBytes);
   if (targetSlice == NULL) {
      fprintf(stderr, "Out of memory copying UFCS target.\n");
      exit(1);
   }

   memcpy(targetSlice, &self->tokens[targetStart], sliceBytes);

   bool outerSpaceBefore = targetSlice[0].spaceBefore;
   targetSlice[0].spaceBefore = false;
   self->count = targetStart;

   Token fnNameToken = srcLine->tokens[dotIndex + 1];
   Token openParenToken = srcLine->tokens[dotIndex + 2];

   fnNameToken.spaceBefore = outerSpaceBefore;
   addToken(self, fnNameToken);

   openParenToken.spaceBefore = false;
   addToken(self, openParenToken);

   for (int k = 0; k < targetCount; k++) {
      addToken(self, targetSlice[k]);
   }

   free(targetSlice);

   if (hasArgsAfterOpenParen(srcLine, dotIndex + 2)) {
      addToken(self, makeSyntheticToken(TOK_COMMA, ",", false));
      *nextArgNeedsSpace = true;
   }
}

static void transformUFCS(Line* self) {
   if (self->isBlank || self->count < 3) {
      return;
   }

   Line out = makeLine(self->depth, self->srcLine, self->isBlank);
   out.opensBlock = self->opensBlock;
   out.explicitBrace = self->explicitBrace;

   bool nextArgNeedsSpace = false;

   for (int i = 0; i < self->count; i++) {
      Token tok = self->tokens[i];

      if (nextArgNeedsSpace) {
         tok.spaceBefore = true;
         nextArgNeedsSpace = false;
      }

      if (isUFCSCallSite(self, i)) {
         if (tryRewriteUFCSDecl(self, i, &out, &nextArgNeedsSpace)) {
            i += 2;
            continue;
         }

         int targetStart = findCallTargetStart((&out));
         if (targetStart < out.count) {
            emitUFCSCall((&out), self, i, targetStart, &nextArgNeedsSpace);
            i += 2;
            continue;
         }
      }

      addToken((&out), tok);
   }

   free(self->tokens);
   *self = out;
}

void transform(LineList* self) {
   for (int i = 0; i < self->count; i++) {
      transformUFCS((&self->items[i]));
   }
}


static void printIndent(FILE* out, int depth) {
   int totalSpaces = depth * 3;
   for (int i = 0; i < totalSpaces; i++) {
      fputc(' ', out);
   }
}

static int nextCodeDepth(LineList* self, int index) {
   for (int i = index + 1; i < self->count; i++) {
      if (!self->items[i].isBlank) {
         return self->items[i].depth;
      }
   }
   return 0;
}

void emitC(LineList* self, FILE* out) {
   int currentDepth = 0;
   bool explicitBraceStack[128];
   for (int s = 0; s < 128; s++) {
      explicitBraceStack[s] = false;
   }

   for (int i = 0; i < self->count; i++) {
      Line line = self->items[i];

      if (line.isBlank) {
         int targetDepth = nextCodeDepth(self, i);
         while (currentDepth > targetDepth) {
            if (!explicitBraceStack[currentDepth]) {
               printIndent(out, currentDepth - 1);
               fprintf(out, "}\n");
            }
            currentDepth -= 1;
         }
         fputc('\n', out);
         continue;
      }

      /// Close any indented blocks that ended before this line's depth
      while (currentDepth > line.depth) {
         if (!explicitBraceStack[currentDepth]) {
            printIndent(out, currentDepth - 1);
            fprintf(out, "}\n");
         }
         currentDepth -= 1;
      }

      printIndent(out, line.depth);

      bool wrapCondition = false;
      bool suppressSpace = false;

      for (int t = 0; t < line.count; t++) {
         Token tok = line.tokens[t];
         Token next = tok;
         if (t + 1 < line.count) {
            next = line.tokens[t + 1];
         }

         /// Skip trailing ':' because opensBlock emits ' {' below
         if (t == line.count - 1 && tok.type == TOK_COLON && line.opensBlock) {
            break;
         }

         if (tok.spaceBefore && !suppressSpace) {
            fputc(' ', out);
         }
         suppressSpace = false;

         if (tok.type == TOK_KW_NULL) {
            fprintf(out, "NULL");
         }
         else {
            fprintf(out, "%.*s", tok.length, tok.start);
         }

         if (tok.type == TOK_KW_COND && next.type != TOK_LPAREN) {
            fprintf(out, " (");
            wrapCondition = true;
            suppressSpace = true;
         }
      }

      if (wrapCondition) {
         fputc(')', out);
      }

      if (line.opensBlock) {
         if (!line.explicitBrace) {
            fprintf(out, " {");
         }
         fprintf(out, "\n");
         currentDepth = line.depth + 1;
         if (currentDepth < 128) {
            explicitBraceStack[currentDepth] = line.explicitBrace;
         }
      }
      else {
         Token last = line.tokens[line.count - 1];
         bool skipSemi = last.type == TOK_DOC_COMMENT || isSemiToken(last) || last.type == TOK_COMMA || last.type == TOK_RBRACE || line.tokens[0].start[0] == '#';
         if (!skipSemi) {
            fputc(';', out);
         }
         fputc('\n', out);
      }
   }

   /// Close any remaining blocks at EOF
   while (currentDepth > 0) {
      if (!explicitBraceStack[currentDepth]) {
         printIndent(out, currentDepth - 1);
         fprintf(out, "}\n");
      }
      currentDepth -= 1;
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

   char* bufferStart = malloc((size_t)size + 1);
   if (bufferStart == NULL) {
      fclose(source);
      return NULL;
   }

   size_t bytesRead = fread(bufferStart, 1, (size_t)size, source);
   if (bytesRead != (size_t)size) {
      fclose(source);
      free(bufferStart);
      return NULL;
   }

   bufferStart[bytesRead] = '\0';
   fclose(source);
   return bufferStart;
}
