#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if (!defined(_WIN32))
#include <dirent.h>
#endif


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
   TOK_KW_PREFIX,
   TOK_KW_IMPORT,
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
   const char* srcFile;
   bool isBlank;
   bool opensBlock;
   bool explicitBrace;
   Token* tokens;
   int count;
   int capacity;
} Line;

typedef struct {
   char** items;
   int count;
   int capacity;
} StringList;

typedef struct {
   Line* items;
   int count;
   int capacity;
   StringList sourceFiles;
} LineList;

typedef struct {
   const char* cursor;
   int line;
   const char* currentFile;
   int indentWidth;
   int parenDepth;
} Lexer;

typedef struct {
   StringList visitedPaths;
   StringList cFiles;
   StringList ccFlags;
} BuildGraph;

typedef struct {
   char* modPrefix;
   bool hasExports;
   StringList exportedSymbols;
   StringList importedNamespaces;
   StringList importedCPrefixes;
   bool hadError;
} ModuleInfo;

static char* loadInFile(const char* fileAddress);
static char* loadWithBrings(const char* entryFile);
static LineList tokenize(const char* bufferStart);
static void transform(LineList* self);
static void emitC(LineList* self, FILE* out);
static void freeAll(LineList* self);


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

static Line makeLine(int depth, int srcLine, const char* srcFile, bool isBlank) {
   Line line;
   line.depth = depth;
   line.srcLine = srcLine;
   line.srcFile = srcFile;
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

static char* copyCString(const char* str) {
   size_t len = strlen(str);
   char* copy = malloc(len + 1);
   if (copy == NULL) {
      fprintf(stderr, "Out of memory copying string.\n");
      exit(1);
   }
   memcpy(copy, str, len + 1);
   return copy;
}

static StringList makeStringList() {
   StringList list;
   list.items = NULL;
   list.count = 0;
   list.capacity = 0;
   return list;
}

static bool containsStr(StringList* self, const char* value) {
   for (int i = 0; i < self->count; i++) {
      if (strcmp(self->items[i], value) == 0) {
         return true;
      }
   }
   return false;
}

static void addOwned(StringList* self, char* ownedStr) {
   if (self->count >= self->capacity) {
      if (self->capacity == 0) {
         self->capacity = 16;
      }
      else {
         self->capacity = self->capacity * 2;
      }

      size_t bytes = sizeof(char*) * (size_t)self->capacity;
      self->items = realloc(self->items, bytes);
      if (self->items == NULL) {
         fprintf(stderr, "Out of memory growing string list.\n");
         exit(1);
      }
   }

   self->items[self->count] = ownedStr;
   self->count += 1;
}

static void addUniqueCopy(StringList* self, const char* str) {
   if (containsStr(self, str)) {
      return;
   }
   addOwned(self, copyCString(str));
}

static const char* internStr(StringList* self, const char* str) {
   for (int i = 0; i < self->count; i++) {
      if (strcmp(self->items[i], str) == 0) {
         return self->items[i];
      }
   }
   addOwned(self, copyCString(str));
   return self->items[self->count - 1];
}

static void freeAllStrings(StringList* self) {
   for (int i = 0; i < self->count; i++) {
      free(self->items[i]);
   }
   free(self->items);
   self->items = NULL;
   self->count = 0;
   self->capacity = 0;
}

static ModuleInfo makeModuleInfo() {
   ModuleInfo info;
   info.modPrefix = NULL;
   info.hasExports = false;
   info.exportedSymbols = makeStringList();
   info.importedNamespaces = makeStringList();
   info.importedCPrefixes = makeStringList();
   info.hadError = false;
   return info;
}

static void addImportNamespace(ModuleInfo* self, const char* ns, const char* cPrefix) {
   if (containsStr((&self->importedNamespaces), ns)) {
      return;
   }
   addUniqueCopy((&self->importedNamespaces), ns);
   addUniqueCopy((&self->importedCPrefixes), cPrefix);
}

static void freeModuleInfo(ModuleInfo* self) {
   if (self->modPrefix != NULL) {
      free(self->modPrefix);
      self->modPrefix = NULL;
   }
   freeAllStrings((&self->exportedSymbols));
   freeAllStrings((&self->importedNamespaces));
   freeAllStrings((&self->importedCPrefixes));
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

static void freeAll(LineList* self) {
   for (int i = 0; i < self->count; i++) {
      free(self->items[i].tokens);
   }

   free(self->items);
   self->items = NULL;
   self->count = 0;
   self->capacity = 0;
   freeAllStrings((&self->sourceFiles));
}

typedef struct {
   char* data;
   int count;
   int capacity;
} TextBuffer;

typedef struct {
   char** paths;
   int count;
   int capacity;
} BringHistory;

static TextBuffer makeTextBuffer() {
   TextBuffer buf;
   buf.data = malloc(1024);
   if (buf.data == NULL) {
      fprintf(stderr, "Out of memory creating text buffer.\n");
      exit(1);
   }
   buf.data[0] = '\0';
   buf.count = 0;
   buf.capacity = 1024;
   return buf;
}

static void appendSlice(TextBuffer* self, const char* src, int len) {
   if (len <= 0) {
      return;
   }
   while (self->count + len + 1 > self->capacity) {
      self->capacity = self->capacity * 2;
      self->data = realloc(self->data, (size_t)self->capacity);
      if (self->data == NULL) {
         fprintf(stderr, "Out of memory growing text buffer.\n");
         exit(1);
      }
   }

   memcpy(self->data + self->count, src, (size_t)len);
   self->count += len;
   self->data[self->count] = '\0';
}

static void appendChar(TextBuffer* self, char c) {
   char tmp[1];
   tmp[0] = c;
   appendSlice(self, tmp, 1);
}

static void emitSourceMarker(TextBuffer* out, int lineNum, const char* filePath) {
   char numBuf[32];
   sprintf(numBuf, "\x01%d \"", lineNum);
   appendSlice(out, numBuf, (int)strlen(numBuf));
   appendSlice(out, filePath, (int)strlen(filePath));
   appendSlice(out, "\"\n", 2);
}

static BringHistory makeBringHistory() {
   BringHistory hist;
   hist.paths = NULL;
   hist.count = 0;
   hist.capacity = 0;
   return hist;
}

static bool contains(BringHistory* self, const char* canonicalPath) {
   for (int i = 0; i < self->count; i++) {
      if (strcmp(self->paths[i], canonicalPath) == 0) {
         return true;
      }
   }
   return false;
}

static void add(BringHistory* self, char* canonicalPath) {
   if (self->count >= self->capacity) {
      if (self->capacity == 0) {
         self->capacity = 16;
      }
      else {
         self->capacity = self->capacity * 2;
      }

      size_t bytes = sizeof(char*) * (size_t)self->capacity;
      self->paths = realloc(self->paths, bytes);
      if (self->paths == NULL) {
         fprintf(stderr, "Out of memory growing bring history.\n");
         exit(1);
      }
   }

   self->paths[self->count] = canonicalPath;
   self->count += 1;
}

static void freeHistory(BringHistory* self) {
   for (int i = 0; i < self->count; i++) {
      free(self->paths[i]);
   }
   free(self->paths);
   self->paths = NULL;
   self->count = 0;
   self->capacity = 0;
}

static char* resolveRelativePath(const char* callerFile, const char* targetPath) {
   if (targetPath[0] == '/' || targetPath[0] == '\\') {
      return copyCString(targetPath);
   }

   int lastSlash = -1;
   int callerLen = (int)strlen(callerFile);
   for (int i = 0; i < callerLen; i++) {
      if (callerFile[i] == '/' || callerFile[i] == '\\') {
         lastSlash = i;
      }
   }

   int dirLen = lastSlash + 1;
   int targetLen = (int)strlen(targetPath);
   char* combined = malloc((size_t)(dirLen + targetLen + 1));
   if (combined == NULL) {
      fprintf(stderr, "Out of memory resolving path.\n");
      exit(1);
   }

   if (dirLen > 0) {
      memcpy(combined, callerFile, (size_t)dirLen);
   }
   memcpy(combined + dirLen, targetPath, (size_t)(targetLen + 1));
   return combined;
}

static char* parseBringTarget(const char* filePath, int lineNum, const char* lineStart, int lineLen) {
   int pos = 0;
   while (pos < lineLen && (lineStart[pos] == ' ' || lineStart[pos] == '\t' || lineStart[pos] == '\r')) {
      pos += 1;
   }

   if (lineLen - pos < 6) {
      return NULL;
   }

   if (memcmp(lineStart + pos, "bring", 5) != 0) {
      return NULL;
   }

   char afterBring = lineStart[pos + 5];
   if (afterBring != ' ' && afterBring != '\t') {
      return NULL;
   }

   if (pos > 0) {
      fprintf(stderr, "%s:%d: 'bring' is only allowed at the root level (column 0).\n", filePath, lineNum);
      exit(1);
   }

   pos += 5;
   while (pos < lineLen && (lineStart[pos] == ' ' || lineStart[pos] == '\t')) {
      pos += 1;
   }

   if (pos >= lineLen || lineStart[pos] != '"') {
      return NULL;
   }

   pos += 1;
   int pathStart = pos;
   while (pos < lineLen && lineStart[pos] != '"') {
      pos += 1;
   }

   if (pos >= lineLen || lineStart[pos] != '"') {
      return NULL;
   }

   int pathLen = pos - pathStart;
   if (pathLen <= 0) {
      return NULL;
   }

   char* target = malloc((size_t)(pathLen + 1));
   if (target == NULL) {
      fprintf(stderr, "Out of memory parsing bring path.\n");
      exit(1);
   }

   memcpy(target, lineStart + pathStart, (size_t)pathLen);
   target[pathLen] = '\0';
   return target;
}

static void expandBringsRecursive(const char* filePath, BringHistory* history, TextBuffer* out) {
   char* canonical = realpath(filePath, NULL);
   if (canonical == NULL) {
      fprintf(stderr, "Failed to resolve file: %s\n", filePath);
      exit(1);
   }

   if (contains(history, canonical)) {
      free(canonical);
      return;
   }

   add(history, canonical);

   char* raw = loadInFile(canonical);
   if (raw == NULL) {
      fprintf(stderr, "Failed to load file: %s\n", canonical);
      exit(1);
   }

   emitSourceMarker(out, 1, canonical);

   const char* cursor = raw;
   int lineNum = 1;
   while (*cursor != '\0') {
      const char* lineStart = cursor;
      while (*cursor != '\n' && *cursor != '\0') {
         cursor += 1;
      }

      int lineLen = (int)(cursor - lineStart);
      bool hasNewline = (*cursor == '\n');
      if (hasNewline) {
         cursor += 1;
      }

      char* targetRel = parseBringTarget(canonical, lineNum, lineStart, lineLen);
      if (targetRel != NULL) {
         char* targetPath = resolveRelativePath(canonical, targetRel);
         free(targetRel);

         int beforeCount = out->count;
         expandBringsRecursive(targetPath, history, out);
         free(targetPath);

         if (out->count > beforeCount && out->data[out->count - 1] != '\n') {
            appendChar(out, '\n');
         }
         emitSourceMarker(out, lineNum + 1, canonical);
      }
      else {
         appendSlice(out, lineStart, lineLen);
         if (hasNewline) {
            appendChar(out, '\n');
         }
      }

      lineNum += 1;
   }

   free(raw);
}

static char* loadWithBrings(const char* entryFile) {
   BringHistory history = makeBringHistory();
   TextBuffer out = makeTextBuffer();

   expandBringsRecursive(entryFile, &history, &out);
   freeHistory((&history));
   return out.data;
}

static char* loadInFile(const char* fileAddress) {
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
   if (sliceEquals(start, length, "prefix")) {
      return TOK_KW_PREFIX;
   }
   if (sliceEquals(start, length, "import")) {
      return TOK_KW_IMPORT;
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

static LineList tokenize(const char* bufferStart) {
   Lexer lex;
   lex.cursor = bufferStart;
   lex.line = 1;
   lex.currentFile = NULL;
   lex.indentWidth = 0;
   lex.parenDepth = 0;

   LineList list;
   list.items = NULL;
   list.count = 0;
   list.capacity = 0;
   list.sourceFiles = makeStringList();

   while (*lex.cursor != '\0') {
      /// 0. Process internal source-location markers injected across 'bring' splices
      if (*lex.cursor == '\x01') {
         lex.cursor += 1;
         int parsedLine = 0;
         while (isDigit(*lex.cursor)) {
            parsedLine = parsedLine * 10 + (*lex.cursor - '0');
            lex.cursor += 1;
         }
         if (*lex.cursor == ' ') {
            lex.cursor += 1;
         }
         if (*lex.cursor == '"') {
            lex.cursor += 1;
            const char* pathStart = lex.cursor;
            while (*lex.cursor != '"' && *lex.cursor != '\0' && *lex.cursor != '\n') {
               lex.cursor += 1;
            }
            int pathLen = (int)(lex.cursor - pathStart);
            if (*lex.cursor == '"') {
               lex.cursor += 1;
            }
            char* tmpPath = malloc((size_t)(pathLen + 1));
            if (tmpPath == NULL) {
               fprintf(stderr, "Out of memory parsing source marker.\n");
               exit(1);
            }
            memcpy(tmpPath, pathStart, (size_t)pathLen);
            tmpPath[pathLen] = '\0';
            lex.currentFile = internStr((&list.sourceFiles), tmpPath);
            free(tmpPath);
         }
         while (*lex.cursor != '\n' && *lex.cursor != '\0') {
            lex.cursor += 1;
         }
         if (*lex.cursor == '\n') {
            lex.cursor += 1;
         }
         lex.line = parsedLine;
         continue;
      }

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
         Line blank = makeLine(0, lex.line, lex.currentFile, true);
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

      Line current = makeLine(lineDepth, lex.line, lex.currentFile, false);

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

               current = makeLine(current.depth + 1, lex.line, lex.currentFile, false);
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

static bool isDoubleColonToken(Token tok) {
   return tok.type == TOK_SYMBOL && tok.length == 2 && tok.start[0] == ':' && tok.start[1] == ':';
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

static int ufcsCalleeTokenCount(Line* self, int dotIndex) {
   if (self->tokens[dotIndex].type != TOK_DOT) {
      return 0;
   }
   if (dotIndex + 2 < self->count && self->tokens[dotIndex + 1].type == TOK_WORD && self->tokens[dotIndex + 2].type == TOK_LPAREN) {
      return 1;
   }
   if (dotIndex + 4 < self->count && self->tokens[dotIndex + 1].type == TOK_WORD && isDoubleColonToken(self->tokens[dotIndex + 2]) && self->tokens[dotIndex + 3].type == TOK_WORD && self->tokens[dotIndex + 4].type == TOK_LPAREN) {
      return 3;
   }
   return 0;
}

static bool isUFCSCallSite(Line* self, int index) {
   return (ufcsCalleeTokenCount(self, index) > 0);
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
   if (ufcsCalleeTokenCount(self, dotIndex) != 1) {
      return false;
   }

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

      if (isControlWord(tok)) {
         break;
      }

      if (type == TOK_RPAREN || type == TOK_RBRACKET) {
         int openIndex = findMatchingOpenBracket(self, pos);
         if (openIndex < 0) {
            return pos + 1;
         }
         if (pos < self->count - 1 && type == TOK_RPAREN && openIndex > 0 && isControlWord(self->tokens[openIndex - 1])) {
            return pos + 1;
         }
         pos = openIndex - 1;
         continue;
      }

      if (type == TOK_WORD || type == TOK_LITERAL || type == TOK_DOT || isArrowToken(tok) || isDoubleColonToken(tok)) {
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

   int calleeLen = ufcsCalleeTokenCount(srcLine, dotIndex);
   int openParenIndex = dotIndex + 1 + calleeLen;

   for (int c = 0; c < calleeLen; c++) {
      Token calleeTok = srcLine->tokens[dotIndex + 1 + c];
      if (c == 0) {
         calleeTok.spaceBefore = outerSpaceBefore;
      }
      else {
         calleeTok.spaceBefore = false;
      }
      addToken(self, calleeTok);
   }

   Token openParenToken = srcLine->tokens[openParenIndex];
   openParenToken.spaceBefore = false;
   addToken(self, openParenToken);

   for (int k = 0; k < targetCount; k++) {
      addToken(self, targetSlice[k]);
   }

   free(targetSlice);

   if (hasArgsAfterOpenParen(srcLine, openParenIndex)) {
      addToken(self, makeSyntheticToken(TOK_COMMA, ",", false));
      *nextArgNeedsSpace = true;
   }
}

static void transformUFCS(Line* self) {
   if (self->isBlank || self->count < 3) {
      return;
   }

   Line out = makeLine(self->depth, self->srcLine, self->srcFile, self->isBlank);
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
            int calleeLen = ufcsCalleeTokenCount(self, i);
            emitUFCSCall((&out), self, i, targetStart, &nextArgNeedsSpace);
            i += 1 + calleeLen;
            continue;
         }
      }

      addToken((&out), tok);
   }

   free(self->tokens);
   *self = out;
}

static void transform(LineList* self) {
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

static void emitLineDirective(FILE* out, int srcLine, const char* srcFile) {
   fprintf(out, "#line %d \"", srcLine);
   for (int i = 0; srcFile[i] != '\0'; i++) {
      char c = srcFile[i];
      if (c == '\\') {
         fputc('/', out);
      }
      else {
         fputc(c, out);
      }
   }
   fprintf(out, "\"\n");
}

static int nextCodeDepth(LineList* self, int index) {
   for (int i = index + 1; i < self->count; i++) {
      if (!self->items[i].isBlank) {
         return self->items[i].depth;
      }
   }
   return 0;
}

static bool isTypeKeywordToken(Token tok) {
   if (tok.type != TOK_WORD) {
      return false;
   }
   if (sliceEquals(tok.start, tok.length, "typedef")) {
      return true;
   }
   if (sliceEquals(tok.start, tok.length, "struct")) {
      return true;
   }
   if (sliceEquals(tok.start, tok.length, "enum")) {
      return true;
   }
   if (sliceEquals(tok.start, tok.length, "union")) {
      return true;
   }
   return false;
}

static bool isArcTypeKeywordToken(Token tok) {
   if (tok.type != TOK_WORD) {
      return false;
   }
   if (sliceEquals(tok.start, tok.length, "Type")) {
      return true;
   }
   if (sliceEquals(tok.start, tok.length, "Enum")) {
      return true;
   }
   return false;
}

static bool isStorageSpecifierToken(Token tok) {
   if (tok.type != TOK_WORD) {
      return false;
   }
   if (sliceEquals(tok.start, tok.length, "static")) {
      return true;
   }
   if (sliceEquals(tok.start, tok.length, "extern")) {
      return true;
   }
   return false;
}

static bool isFunctionSignature(Line* self) {
   for (int i = 0; i < self->count; i++) {
      TokenType type = self->tokens[i].type;
      if (type == TOK_ASSIGN) {
         return false;
      }
      if (type == TOK_LPAREN) {
         return i > 0 && self->tokens[i - 1].type == TOK_WORD;
      }
   }
   return false;
}

static bool isMainFunction(Line* self) {
   for (int i = 0; i < self->count; i++) {
      TokenType type = self->tokens[i].type;
      if (type == TOK_ASSIGN) {
         return false;
      }
      if (type == TOK_LPAREN) {
         if (i > 0 && self->tokens[i - 1].type == TOK_WORD) {
            Token nameTok = self->tokens[i - 1];
            return sliceEquals(nameTok.start, nameTok.length, "main");
         }
         return false;
      }
   }
   return false;
}

static const char* resolveNamespace(ModuleInfo* self, const char* nsStart, int nsLen) {
   if (self->modPrefix != NULL && sliceEquals(nsStart, nsLen, self->modPrefix)) {
      return self->modPrefix;
   }
   for (int i = 0; i < self->importedNamespaces.count; i++) {
      if (sliceEquals(nsStart, nsLen, self->importedNamespaces.items[i])) {
         return self->importedCPrefixes.items[i];
      }
   }
   return NULL;
}

static bool hasExportedSymbol(ModuleInfo* self, const char* symStart, int symLen) {
   for (int i = 0; i < self->exportedSymbols.count; i++) {
      if (sliceEquals(symStart, symLen, self->exportedSymbols.items[i])) {
         return true;
      }
   }
   return false;
}

static void printPrefixedIdent(FILE* out, const char* prefix, const char* nameStart, int nameLen) {
   int pLen = (int)strlen(prefix);
   if (pLen > 0 && prefix[pLen - 1] == '_') {
      fprintf(out, "%s%.*s", prefix, nameLen, nameStart);
   }
   else {
      fprintf(out, "%s_%.*s", prefix, nameLen, nameStart);
   }
}

static char* makePrefixedCString(const char* prefix, const char* nameStart, int nameLen) {
   int pLen = (int)strlen(prefix);
   bool hasUnderscore = (pLen > 0 && prefix[pLen - 1] == '_');
   int extra = 1;
   if (hasUnderscore) {
      extra = 0;
   }
   char* out = malloc((size_t)(pLen + extra + nameLen + 1));
   if (out == NULL) {
      fprintf(stderr, "Out of memory building prefixed symbol.\n");
      exit(1);
   }
   memcpy(out, prefix, (size_t)pLen);
   if (!hasUnderscore) {
      out[pLen] = '_';
   }
   memcpy(out + pLen + extra, nameStart, (size_t)nameLen);
   out[pLen + extra + nameLen] = '\0';
   return out;
}

static char* makePlainCString(const char* start, int len) {
   char* out = malloc((size_t)(len + 1));
   if (out == NULL) {
      fprintf(stderr, "Out of memory copying token.\n");
      exit(1);
   }
   memcpy(out, start, (size_t)len);
   out[len] = '\0';
   return out;
}

static void extractExportedSymbolFromLine(Line* self, ModuleInfo* info) {
   int startIdx = 1;
   if (startIdx >= self->count) {
      return;
   }

   Token first = self->tokens[startIdx];

   /// export Type Foo / export Type Foo: / export Enum Foo:
   if (isArcTypeKeywordToken(first)) {
      if (startIdx + 1 < self->count && self->tokens[startIdx + 1].type == TOK_WORD) {
         Token nameTok = self->tokens[startIdx + 1];
         char* sym = makePlainCString(nameTok.start, nameTok.length);
         addUniqueCopy((&info->exportedSymbols), sym);
         free(sym);
      }
      return;
   }

   /// export <ret> fnName(...)
   if (isFunctionSignature(self)) {
      for (int i = startIdx; i < self->count; i++) {
         if (self->tokens[i].type == TOK_LPAREN && i > startIdx && self->tokens[i - 1].type == TOK_WORD) {
            Token fnTok = self->tokens[i - 1];
            char* sym = makePlainCString(fnTok.start, fnTok.length);
            addUniqueCopy((&info->exportedSymbols), sym);
            free(sym);
            return;
         }
      }
      return;
   }

   /// export typedef ... Name (single-line)
   if (isTypeKeywordToken(first)) {
      if (!self->opensBlock) {
         for (int i = self->count - 1; i >= startIdx; i--) {
            if (self->tokens[i].type == TOK_WORD) {
               Token typeTok = self->tokens[i];
               char* sym = makePlainCString(typeTok.start, typeTok.length);
               addUniqueCopy((&info->exportedSymbols), sym);
               free(sym);
               return;
            }
         }
      }
      return;
   }

   /// export <type> varName [= ...]
   int limit = self->count;
   for (int i = startIdx; i < self->count; i++) {
      if (self->tokens[i].type == TOK_ASSIGN) {
         limit = i;
         break;
      }
   }
   for (int i = limit - 1; i >= startIdx; i--) {
      if (self->tokens[i].type == TOK_WORD) {
         Token varTok = self->tokens[i];
         char* sym = makePlainCString(varTok.start, varTok.length);
         addUniqueCopy((&info->exportedSymbols), sym);
         free(sym);
         return;
      }
   }
}

static void collectModuleInfo(LineList* self, ModuleInfo* info) {
   bool inExportTypedef = false;

   for (int i = 0; i < self->count; i++) {
      Line line = self->items[i];
      if (line.isBlank || line.count == 0) {
         continue;
      }

      if (line.tokens[0].type == TOK_KW_PREFIX) {
         if (line.depth != 0) {
            fprintf(stderr, "Line %d: 'prefix' is only allowed at the root level.\n", line.srcLine);
            exit(1);
         }
         if (line.count != 2 || line.tokens[1].type != TOK_WORD) {
            fprintf(stderr, "Line %d: Expected 'prefix <name>'.\n", line.srcLine);
            exit(1);
         }
         Token pTok = line.tokens[1];
         char* parsedPrefix = makePlainCString(pTok.start, pTok.length);
         if (info->modPrefix != NULL && strcmp(info->modPrefix, parsedPrefix) != 0) {
            fprintf(stderr, "Line %d: Conflicting 'prefix' declaration '%s' (already '%s').\n", line.srcLine, parsedPrefix, info->modPrefix);
            free(parsedPrefix);
            exit(1);
         }
         if (info->modPrefix == NULL) {
            info->modPrefix = parsedPrefix;
         }
         else {
            free(parsedPrefix);
         }
         continue;
      }

      if (line.depth == 0 && line.tokens[0].type == TOK_KW_EXPORT) {
         info->hasExports = true;
         extractExportedSymbolFromLine((&line), info);
         if (line.count > 1 && isTypeKeywordToken(line.tokens[1]) && line.opensBlock) {
            inExportTypedef = true;
         }
         continue;
      }

      if (inExportTypedef && line.depth == 0 && line.tokens[0].type == TOK_RBRACE) {
         for (int j = line.count - 1; j >= 1; j--) {
            if (line.tokens[j].type == TOK_WORD) {
               Token tTok = line.tokens[j];
               char* sym = makePlainCString(tTok.start, tTok.length);
               addUniqueCopy((&info->exportedSymbols), sym);
               free(sym);
               break;
            }
         }
         inExportTypedef = false;
      }
   }

   if (info->hasExports && info->modPrefix == NULL) {
      fprintf(stderr, "Error: Module defines 'export' symbols without a top-level 'prefix <name>' declaration.\n");
      exit(1);
   }
}

static void emitTokensRange(Line* self, FILE* out, int startIdx, int endIdx, bool stripTrailingColon, ModuleInfo* info, bool applyPrefixing) {
   bool wrapCondition = false;
   bool suppressSpace = false;

   for (int t = startIdx; t < endIdx; t++) {
      Token tok = self->tokens[t];
      Token next = tok;
      if (t + 1 < endIdx) {
         next = self->tokens[t + 1];
      }

      if (stripTrailingColon && t == endIdx - 1 && tok.type == TOK_COLON && self->opensBlock) {
         break;
      }

      if (tok.spaceBefore && !suppressSpace && t > startIdx) {
         fputc(' ', out);
      }
      suppressSpace = false;

      /// Resolve 'ns::Symbol' -> '<cPrefix>_Symbol'
      if (applyPrefixing && t + 2 < endIdx && tok.type == TOK_WORD && isDoubleColonToken(self->tokens[t + 1]) && self->tokens[t + 2].type == TOK_WORD) {
         const char* cPrefix = NULL;
         if (info != NULL) {
            cPrefix = resolveNamespace(info, tok.start, tok.length);
         }
         Token symTok = self->tokens[t + 2];
         if (cPrefix == NULL) {
            if (self->srcFile != NULL) {
               fprintf(stderr, "%s:%d: Unknown module namespace '%.*s'.\n", self->srcFile, self->srcLine, tok.length, tok.start);
            }
            else {
               fprintf(stderr, "Line %d: Unknown module namespace '%.*s'.\n", self->srcLine, tok.length, tok.start);
            }
            if (info != NULL) {
               info->hadError = true;
            }
            fprintf(out, "%.*s::%.*s", tok.length, tok.start, symTok.length, symTok.start);
         }
         else {
            printPrefixedIdent(out, cPrefix, symTok.start, symTok.length);
         }
         t += 2;
         continue;
      }

      if (tok.type == TOK_KW_NULL) {
         fprintf(out, "NULL");
      }
      else if (applyPrefixing && info != NULL && info->modPrefix != NULL && tok.type == TOK_WORD) {
         bool isMemberAccess = (t > startIdx && (self->tokens[t - 1].type == TOK_DOT || isArrowToken(self->tokens[t - 1])));
         if (!isMemberAccess && hasExportedSymbol(info, tok.start, tok.length)) {
            printPrefixedIdent(out, info->modPrefix, tok.start, tok.length);
         }
         else {
            fprintf(out, "%.*s", tok.length, tok.start);
         }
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
}

static void emitExportHeaderAndInterface(Line* self, FILE* outH, FILE* outE, ModuleInfo* info) {
   int startIdx = 1;
   if (startIdx >= self->count) {
      return;
   }

   Token first = self->tokens[startIdx];

   /// Exported Arc-C Type or Enum ('export Type Foo' opaque or 'export Type Foo:' full)
   if (isArcTypeKeywordToken(first)) {
      bool isEnum = sliceEquals(first.start, first.length, "Enum");
      if (startIdx + 1 >= self->count || self->tokens[startIdx + 1].type != TOK_WORD) {
         fprintf(stderr, "Line %d: Expected name after '%.*s'.\n", self->srcLine, first.length, first.start);
         exit(1);
      }

      Token nameTok = self->tokens[startIdx + 1];
      if (outH != NULL) {
         if (isEnum) {
            fprintf(outH, "typedef enum ");
         }
         else {
            fprintf(outH, "typedef struct ");
         }
         printPrefixedIdent(outH, info->modPrefix, nameTok.start, nameTok.length);
         if (self->opensBlock) {
            fprintf(outH, " {\n");
         }
         else {
            fprintf(outH, " ");
            printPrefixedIdent(outH, info->modPrefix, nameTok.start, nameTok.length);
            fprintf(outH, ";\n");
         }
      }

      if (outE != NULL) {
         emitTokensRange(self, outE, 0, self->count, false, info, false);
         fprintf(outE, "\n");
      }
      return;
   }

   /// Exported function prototype / definition
   if (isFunctionSignature(self)) {
      int endIdx = self->count;
      if (self->opensBlock) {
         endIdx -= 1;
      }

      if (outH != NULL) {
         emitTokensRange(self, outH, startIdx, endIdx, false, info, true);
         fprintf(outH, ";\n");
      }

      if (outE != NULL) {
         emitTokensRange(self, outE, 0, endIdx, false, info, false);
         fprintf(outE, "\n");
      }
      return;
   }

   /// Exported C-style typedef/struct/enum
   if (isTypeKeywordToken(first)) {
      if (outH != NULL) {
         emitTokensRange(self, outH, startIdx, self->count, true, info, true);
         if (self->opensBlock) {
            if (!self->explicitBrace) {
               fprintf(outH, " {");
            }
            fputc('\n', outH);
         }
         else {
            Token last = self->tokens[self->count - 1];
            if (!isSemiToken(last)) {
               fputc(';', outH);
            }
            fputc('\n', outH);
         }
      }

      if (outE != NULL) {
         emitTokensRange(self, outE, 0, self->count, false, info, false);
         fprintf(outE, "\n");
      }
      return;
   }

   /// Exported global variable -> 'extern <type> <prefix>_<name>;' in .h
   int assignIdx = -1;
   for (int i = startIdx; i < self->count; i++) {
      if (self->tokens[i].type == TOK_ASSIGN) {
         assignIdx = i;
         break;
      }
   }

   int declEnd = self->count;
   if (assignIdx >= 0) {
      declEnd = assignIdx;
   }

   if (declEnd <= startIdx) {
      return;
   }

   if (outH != NULL) {
      fprintf(outH, "extern ");
      emitTokensRange(self, outH, startIdx, declEnd, false, info, true);
      Token lastDecl = self->tokens[declEnd - 1];
      if (!isSemiToken(lastDecl)) {
         fputc(';', outH);
      }
      fprintf(outH, "\n");
   }

   if (outE != NULL) {
      emitTokensRange(self, outE, 0, declEnd, false, info, false);
      fprintf(outE, "\n");
   }
}

static void emitModule(LineList* self, FILE* outC, FILE* outH, FILE* outE, const char* headerIncludeName, StringList* importedHeaders, ModuleInfo* info, bool emitLineDirectives) {
   if (outH != NULL && headerIncludeName != NULL) {
      fprintf(outC, "#include \"%s\"\n\n", headerIncludeName);
      fprintf(outH, "#ifndef ARCC_%s_H\n#define ARCC_%s_H\n\n", info->modPrefix, info->modPrefix);
      if (importedHeaders != NULL) {
         for (int h = 0; h < importedHeaders->count; h++) {
            fprintf(outH, "#include %s\n", importedHeaders->items[h]);
         }
         if (importedHeaders->count > 0) {
            fputc('\n', outH);
         }
      }
   }

   if (outE != NULL && info != NULL && info->modPrefix != NULL) {
      fprintf(outE, "prefix %s\n\n", info->modPrefix);
   }

   int currentDepth = 0;
   bool explicitBraceStack[128];
   for (int s = 0; s < 128; s++) {
      explicitBraceStack[s] = false;
   }

   bool inExportedTypeBlock = false;
   char* closingTypeName = NULL;
   bool closingNeedsSemi = false;
   int pendingDocStart = -1;
   int pendingDocEnd = -1;
   int lastEmittedLine = -1;
   const char* lastEmittedFile = NULL;

   for (int i = 0; i < self->count; i++) {
      Line line = self->items[i];

      if (line.isBlank) {
         int targetDepth = nextCodeDepth(self, i);
         while (currentDepth > targetDepth) {
            if (!explicitBraceStack[currentDepth]) {
               FILE* targetOut = outC;
               if (inExportedTypeBlock && outH != NULL) {
                  targetOut = outH;
               }
               printIndent(targetOut, currentDepth - 1);
               if (currentDepth == 1 && closingTypeName != NULL) {
                  fprintf(targetOut, "} %s;\n", closingTypeName);
                  free(closingTypeName);
                  closingTypeName = NULL;
                  closingNeedsSemi = false;
               }
               else if (currentDepth == 1 && closingNeedsSemi) {
                  fprintf(targetOut, "};\n");
                  closingNeedsSemi = false;
               }
               else {
                  fprintf(targetOut, "}\n");
               }
            }
            currentDepth -= 1;
         }
         if (currentDepth == 0 && inExportedTypeBlock) {
            if (outH != NULL) {
               fputc('\n', outH);
            }
            if (outE != NULL) {
               fputc('\n', outE);
            }
            inExportedTypeBlock = false;
            continue;
         }
         else if (inExportedTypeBlock && outH != NULL) {
            fputc('\n', outH);
            continue;
         }
         fputc('\n', outC);
         continue;
      }

      if (line.count == 0) {
         continue;
      }

      /// Close any indented blocks that ended before this line's depth
      while (currentDepth > line.depth) {
         if (!explicitBraceStack[currentDepth]) {
            FILE* targetOut = outC;
            if (inExportedTypeBlock && outH != NULL) {
               targetOut = outH;
            }
            printIndent(targetOut, currentDepth - 1);
            if (currentDepth == 1 && closingTypeName != NULL) {
               fprintf(targetOut, "} %s;\n", closingTypeName);
               free(closingTypeName);
               closingTypeName = NULL;
               closingNeedsSemi = false;
            }
            else if (currentDepth == 1 && closingNeedsSemi) {
               fprintf(targetOut, "};\n");
               closingNeedsSemi = false;
            }
            else {
               fprintf(targetOut, "}\n");
            }
         }
         currentDepth -= 1;
      }

      if (currentDepth == 0 && inExportedTypeBlock && line.tokens[0].type != TOK_RBRACE) {
         inExportedTypeBlock = false;
      }

      /// Track consecutive doc comments at root level so they carry into .h if followed by export
      if (line.depth == 0 && line.tokens[0].type == TOK_DOC_COMMENT) {
         if (pendingDocStart < 0) {
            pendingDocStart = i;
         }
         pendingDocEnd = i;
      }

      /// Consume 'prefix' at root level (already extracted by collectModuleInfo)
      if (line.tokens[0].type == TOK_KW_PREFIX) {
         pendingDocStart = -1;
         pendingDocEnd = -1;
         continue;
      }

      /// Handle 'import' lines at root level (forwarded to .e and emitted as #include in .c)
      if (line.tokens[0].type == TOK_KW_IMPORT) {
         if (line.depth != 0) {
            fprintf(stderr, "Line %d: 'import' is only allowed at the root level.\n", line.srcLine);
            exit(1);
         }
         if (outE != NULL) {
            emitTokensRange((&line), outE, 0, line.count, false, info, false);
            fprintf(outE, "\n");
         }
         pendingDocStart = -1;
         pendingDocEnd = -1;
         continue;
      }

      bool isRootExport = (line.depth == 0 && line.tokens[0].type == TOK_KW_EXPORT);
      if (isRootExport) {
         if (pendingDocStart >= 0 && outH != NULL) {
            for (int d = pendingDocStart; d <= pendingDocEnd; d++) {
               Line docLine = self->items[d];
               if (!docLine.isBlank) {
                  emitTokensRange((&docLine), outH, 0, docLine.count, false, info, false);
                  fputc('\n', outH);
               }
            }
         }
         pendingDocStart = -1;
         pendingDocEnd = -1;

         emitExportHeaderAndInterface((&line), outH, outE, info);

         if (line.count > 1 && isArcTypeKeywordToken(line.tokens[1])) {
            if (line.opensBlock && line.count > 2 && line.tokens[2].type == TOK_WORD) {
               Token nameTok = line.tokens[2];
               closingTypeName = makePrefixedCString(info->modPrefix, nameTok.start, nameTok.length);
               closingNeedsSemi = true;
               inExportedTypeBlock = true;
               currentDepth = 1;
               explicitBraceStack[1] = false;
            }
            continue;
         }

         if (line.count > 1 && isTypeKeywordToken(line.tokens[1])) {
            if (line.opensBlock) {
               inExportedTypeBlock = true;
               currentDepth = 1;
               explicitBraceStack[1] = line.explicitBrace;
            }
            if (outH != NULL) {
               continue;
            }
         }
      }
      else if (line.depth == 0 && line.tokens[0].type != TOK_DOC_COMMENT) {
         pendingDocStart = -1;
         pendingDocEnd = -1;
      }

      /// Route indented fields and closing '}' of an exported type block to .h and .e
      if (inExportedTypeBlock && outH != NULL) {
         if (outE != NULL && (line.depth > 0 || line.tokens[0].type == TOK_RBRACE)) {
            printIndent(outE, line.depth);
            emitTokensRange((&line), outE, 0, line.count, false, info, false);
            fprintf(outE, "\n");
         }

         printIndent(outH, line.depth);
         emitTokensRange((&line), outH, 0, line.count, true, info, true);
         if (line.opensBlock) {
            if (!line.explicitBrace) {
               fprintf(outH, " {");
            }
            fprintf(outH, "\n");
            currentDepth = line.depth + 1;
            if (currentDepth < 128) {
               explicitBraceStack[currentDepth] = line.explicitBrace;
            }
         }
         else {
            Token last = line.tokens[line.count - 1];
            bool skipSemi = last.type == TOK_DOC_COMMENT || isSemiToken(last) || last.type == TOK_COMMA || last.type == TOK_RBRACE || line.tokens[0].start[0] == '#';
            if (!skipSemi) {
               fputc(';', outH);
            }
            fputc('\n', outH);
         }
         if (line.depth == 0 && line.tokens[0].type == TOK_RBRACE) {
            inExportedTypeBlock = false;
         }
         continue;
      }

      /// Handle non-exported root-level 'Type Foo' / 'Type Foo:' / 'Enum Foo:'
      if (line.depth == 0 && !isRootExport && isArcTypeKeywordToken(line.tokens[0])) {
         if (line.count < 2 || line.tokens[1].type != TOK_WORD) {
            fprintf(stderr, "Line %d: Expected name after '%.*s'.\n", line.srcLine, line.tokens[0].length, line.tokens[0].start);
            exit(1);
         }
         bool isEnum = sliceEquals(line.tokens[0].start, line.tokens[0].length, "Enum");
         Token nameTok = line.tokens[1];
         bool alreadyExportedOpaque = (info != NULL && hasExportedSymbol(info, nameTok.start, nameTok.length));

         printIndent(outC, 0);
         if (!line.opensBlock) {
            if (isEnum) {
               fprintf(outC, "typedef enum %.*s %.*s;\n", nameTok.length, nameTok.start, nameTok.length, nameTok.start);
            }
            else {
               fprintf(outC, "typedef struct %.*s %.*s;\n", nameTok.length, nameTok.start, nameTok.length, nameTok.start);
            }
            continue;
         }

         if (alreadyExportedOpaque && info->modPrefix != NULL) {
            char* prefixedName = makePrefixedCString(info->modPrefix, nameTok.start, nameTok.length);
            if (isEnum) {
               fprintf(outC, "enum %s {\n", prefixedName);
            }
            else {
               fprintf(outC, "struct %s {\n", prefixedName);
            }
            free(prefixedName);
            closingNeedsSemi = true;
         }
         else {
            if (isEnum) {
               fprintf(outC, "typedef enum %.*s {\n", nameTok.length, nameTok.start);
            }
            else {
               fprintf(outC, "typedef struct %.*s {\n", nameTok.length, nameTok.start);
            }
            closingTypeName = makePlainCString(nameTok.start, nameTok.length);
            closingNeedsSemi = true;
         }

         currentDepth = 1;
         explicitBraceStack[1] = false;
         continue;
      }

      /// Emit #line directive when compiling directly to an executable or --check
      if (emitLineDirectives && line.srcFile != NULL && line.srcFile[0] != '\0') {
         bool fileChanged = (lastEmittedFile == NULL || strcmp(line.srcFile, lastEmittedFile) != 0);
         if (fileChanged || line.srcLine != lastEmittedLine) {
            emitLineDirective(outC, line.srcLine, line.srcFile);
            lastEmittedLine = line.srcLine;
            lastEmittedFile = line.srcFile;
         }
      }

      /// Determine whether to auto-prepend 'static' on root-level non-exported functions/globals
      int emitStartIdx = 0;
      if (isRootExport) {
         emitStartIdx = 1;
      }

      bool autoStatic = false;
      if (line.depth == 0 && !isRootExport && emitStartIdx < line.count) {
         Token first = line.tokens[emitStartIdx];
         bool isDirective = (first.start[0] == '#');
         bool isDoc = (first.type == TOK_DOC_COMMENT);
         bool isBrace = (first.type == TOK_LBRACE || first.type == TOK_RBRACE);
         bool isType = isTypeKeywordToken(first);
         bool isStorage = isStorageSpecifierToken(first);

         if (!isDirective && !isDoc && !isBrace && !isType && !isStorage && !isMainFunction((&line))) {
            autoStatic = true;
         }
      }

      printIndent(outC, line.depth);
      if (autoStatic) {
         fprintf(outC, "static ");
      }

      emitTokensRange((&line), outC, emitStartIdx, line.count, true, info, true);

      if (line.opensBlock) {
         if (!line.explicitBrace) {
            fprintf(outC, " {");
         }
         fprintf(outC, "\n");
         currentDepth = line.depth + 1;
         if (currentDepth < 128) {
            explicitBraceStack[currentDepth] = line.explicitBrace;
         }
      }
      else {
         Token last = line.tokens[line.count - 1];
         bool skipSemi = last.type == TOK_DOC_COMMENT || isSemiToken(last) || last.type == TOK_COMMA || last.type == TOK_RBRACE || line.tokens[0].start[0] == '#';
         if (!skipSemi) {
            fputc(';', outC);
         }
         fputc('\n', outC);
      }
   }

   /// Close any remaining blocks at EOF
   while (currentDepth > 0) {
      if (!explicitBraceStack[currentDepth]) {
         FILE* targetOut = outC;
         if (inExportedTypeBlock && outH != NULL) {
            targetOut = outH;
         }
         printIndent(targetOut, currentDepth - 1);
         if (currentDepth == 1 && closingTypeName != NULL) {
            fprintf(targetOut, "} %s;\n", closingTypeName);
            free(closingTypeName);
            closingTypeName = NULL;
            closingNeedsSemi = false;
         }
         else if (currentDepth == 1 && closingNeedsSemi) {
            fprintf(targetOut, "};\n");
            closingNeedsSemi = false;
         }
         else {
            fprintf(targetOut, "}\n");
         }
      }
      currentDepth -= 1;
   }

   if (closingTypeName != NULL) {
      free(closingTypeName);
   }

   if (outH != NULL && headerIncludeName != NULL) {
      fprintf(outH, "\n#endif\n");
   }
}

static void emitC(LineList* self, FILE* out) {
   ModuleInfo info = makeModuleInfo();
   collectModuleInfo(self, &info);
   emitModule(self, out, NULL, NULL, NULL, NULL, &info, false);
   freeModuleInfo((&info));
}

static BuildGraph makeBuildGraph() {
   BuildGraph graph;
   graph.visitedPaths = makeStringList();
   graph.cFiles = makeStringList();
   graph.ccFlags = makeStringList();
   return graph;
}

static void freeGraph(BuildGraph* self) {
   freeAllStrings((&self->visitedPaths));
   freeAllStrings((&self->cFiles));
   freeAllStrings((&self->ccFlags));
}

static bool fileExists(const char* path) {
   FILE* f = fopen(path, "rb");
   if (f == NULL) {
      return false;
   }
   fclose(f);
   return true;
}

static char* getBaseStem(const char* path) {
   int len = (int)strlen(path);
   int lastSlash = -1;
   int lastDot = -1;

   for (int i = 0; i < len; i++) {
      if (path[i] == '/' || path[i] == '\\') {
         lastSlash = i;
      }
      else if (path[i] == '.') {
         lastDot = i;
      }
   }

   int start = lastSlash + 1;
   int end = len;
   if (lastDot > lastSlash) {
      end = lastDot;
   }

   int stemLen = end - start;
   char* stem = malloc((size_t)(stemLen + 1));
   if (stem == NULL) {
      fprintf(stderr, "Out of memory extracting file stem.\n");
      exit(1);
   }

   memcpy(stem, path + start, (size_t)stemLen);
   stem[stemLen] = '\0';
   return stem;
}

static char* joinDirAndFile(const char* dir, const char* fileName) {
   if (dir == NULL || dir[0] == '\0') {
      return copyCString(fileName);
   }

   int dirLen = (int)strlen(dir);
   int fileLen = (int)strlen(fileName);
   bool needsSlash = (dir[dirLen - 1] != '/' && dir[dirLen - 1] != '\\');

   int extra = 0;
   if (needsSlash) {
      extra = 1;
   }

   char* out = malloc((size_t)(dirLen + extra + fileLen + 1));
   if (out == NULL) {
      fprintf(stderr, "Out of memory joining path.\n");
      exit(1);
   }

   memcpy(out, dir, (size_t)dirLen);
   if (needsSlash) {
      out[dirLen] = '/';
   }
   memcpy(out + dirLen + extra, fileName, (size_t)(fileLen + 1));
   return out;
}

static char* buildWithSuffix(const char* base, const char* suffix) {
   int baseLen = (int)strlen(base);
   int sufLen = (int)strlen(suffix);
   char* out = malloc((size_t)(baseLen + sufLen + 1));
   if (out == NULL) {
      fprintf(stderr, "Out of memory appending suffix.\n");
      exit(1);
   }

   memcpy(out, base, (size_t)baseLen);
   memcpy(out + baseLen, suffix, (size_t)(sufLen + 1));
   return out;
}

static char* resolveImportTarget(const char* importerFile, const char* rawTarget) {
   char* candidate = resolveRelativePath(importerFile, rawTarget);
   if (fileExists(candidate)) {
      return candidate;
   }
   free(candidate);

   char* withAc = buildWithSuffix(rawTarget, ".ac");
   char* acCandidate = resolveRelativePath(importerFile, withAc);
   free(withAc);
   if (fileExists(acCandidate)) {
      return acCandidate;
   }
   free(acCandidate);

   char* withE = buildWithSuffix(rawTarget, ".e");
   char* eCandidate = resolveRelativePath(importerFile, withE);
   free(withE);
   if (fileExists(eCandidate)) {
      return eCandidate;
   }
   free(eCandidate);

   return NULL;
}

static char* extractImportTargetFromLine(Line* line) {
   if (line->count < 2 || line->tokens[0].type != TOK_KW_IMPORT) {
      return NULL;
   }

   Token tok = line->tokens[1];
   if (tok.type == TOK_LITERAL && tok.length >= 3 && tok.start[0] == '"') {
      int pathLen = tok.length - 2;
      char* path = malloc((size_t)(pathLen + 1));
      if (path == NULL) {
         fprintf(stderr, "Out of memory parsing import string.\n");
         exit(1);
      }
      memcpy(path, tok.start + 1, (size_t)pathLen);
      path[pathLen] = '\0';
      return path;
   }

   if (tok.type == TOK_WORD) {
      char* name = malloc((size_t)(tok.length + 1));
      if (name == NULL) {
         fprintf(stderr, "Out of memory parsing import identifier.\n");
         exit(1);
      }
      memcpy(name, tok.start, (size_t)tok.length);
      name[tok.length] = '\0';
      return name;
   }

   return NULL;
}

static bool compileModuleUnit(const char* inputAcPath, const char* outDir, const char* explicitCPath, bool emitLineDirectives, BuildGraph* graph, StringList* parentHeaderIncludes, ModuleInfo* consumerInfo);

static void parseInterfaceFile(const char* eFilePath, const char* outDir, bool emitLineDirectives, BuildGraph* graph, StringList* headerIncludes, ModuleInfo* consumerInfo) {
   char* raw = loadInFile(eFilePath);
   if (raw == NULL) {
      fprintf(stderr, "Failed to read interface file: %s\n", eFilePath);
      exit(1);
   }

   char* ePrefix = getBaseStem(eFilePath);

   const char* cursor = raw;
   while (*cursor != '\0') {
      const char* lineStart = cursor;
      while (*cursor != '\n' && *cursor != '\0') {
         cursor += 1;
      }
      int lineLen = (int)(cursor - lineStart);
      if (*cursor == '\n') {
         cursor += 1;
      }

      int pos = 0;
      while (pos < lineLen && (lineStart[pos] == ' ' || lineStart[pos] == '\t' || lineStart[pos] == '\r')) {
         pos += 1;
      }
      if (pos >= lineLen) {
         continue;
      }
      if (lineStart[pos] == '#' || (lineLen - pos >= 2 && lineStart[pos] == '/' && lineStart[pos + 1] == '/')) {
         continue;
      }

      int trimEnd = lineLen;
      while (trimEnd > pos && (lineStart[trimEnd - 1] == ' ' || lineStart[trimEnd - 1] == '\t' || lineStart[trimEnd - 1] == '\r')) {
         trimEnd -= 1;
      }

      int remLen = trimEnd - pos;
      const char* line = lineStart + pos;

      if (remLen > 7 && memcmp(line, "prefix ", 7) == 0) {
         int argLen = remLen - 7;
         free(ePrefix);
         ePrefix = makePlainCString(line + 7, argLen);
      }
      else if (remLen > 7 && memcmp(line, "header ", 7) == 0) {
         int argLen = remLen - 7;
         char* hdr = makePlainCString(line + 7, argLen);
         if (headerIncludes != NULL) {
            addUniqueCopy(headerIncludes, hdr);
         }
         free(hdr);
      }
      else if (remLen > 7 && memcmp(line, "import ", 7) == 0) {
         int argStart = 7;
         int argLen = remLen - 7;
         if (argLen >= 2 && line[argStart] == '"') {
            argStart += 1;
            argLen -= 2;
         }
         char* relTarget = makePlainCString(line + argStart, argLen);
         char* resolvedSub = resolveImportTarget(eFilePath, relTarget);
         free(relTarget);
         if (resolvedSub != NULL) {
            int subLen = (int)strlen(resolvedSub);
            if (subLen > 2 && memcmp(resolvedSub + subLen - 2, ".e", 2) == 0) {
               parseInterfaceFile(resolvedSub, outDir, emitLineDirectives, graph, headerIncludes, consumerInfo);
            }
            else {
               compileModuleUnit(resolvedSub, outDir, NULL, emitLineDirectives, graph, headerIncludes, consumerInfo);
            }
            free(resolvedSub);
         }
      }
      else if (remLen > 6 && memcmp(line, "cfile ", 6) == 0) {
         int argStart = 6;
         int argLen = remLen - 6;
         if (argLen >= 2 && line[argStart] == '"') {
            argStart += 1;
            argLen -= 2;
         }
         char* relC = makePlainCString(line + argStart, argLen);
         char* resolvedC = resolveRelativePath(eFilePath, relC);
         free(relC);
         addUniqueCopy((&graph->cFiles), resolvedC);
         free(resolvedC);
      }
      else if (remLen > 7 && memcmp(line, "incdir ", 7) == 0) {
         int argStart = 7;
         int argLen = remLen - 7;
         if (argLen >= 2 && line[argStart] == '"') {
            argStart += 1;
            argLen -= 2;
         }
         char* relDir = makePlainCString(line + argStart, argLen);
         char* resolvedDir = resolveRelativePath(eFilePath, relDir);
         free(relDir);
         TextBuffer flag = makeTextBuffer();
         appendSlice((&flag), "-I", 2);
         appendSlice((&flag), resolvedDir, (int)strlen(resolvedDir));
         addUniqueCopy((&graph->ccFlags), flag.data);
         free(flag.data);
         free(resolvedDir);
      }
      else if (remLen > 7 && memcmp(line, "libdir ", 7) == 0) {
         int argStart = 7;
         int argLen = remLen - 7;
         if (argLen >= 2 && line[argStart] == '"') {
            argStart += 1;
            argLen -= 2;
         }
         char* relDir = makePlainCString(line + argStart, argLen);
         char* resolvedDir = resolveRelativePath(eFilePath, relDir);
         free(relDir);
         TextBuffer flag = makeTextBuffer();
         appendSlice((&flag), "-L", 2);
         appendSlice((&flag), resolvedDir, (int)strlen(resolvedDir));
         addUniqueCopy((&graph->ccFlags), flag.data);
         free(flag.data);
         free(resolvedDir);
      }
      else if (remLen > 5 && memcmp(line, "link ", 5) == 0) {
         int argLen = remLen - 5;
         char* linkArg = makePlainCString(line + 5, argLen);
         addUniqueCopy((&graph->ccFlags), linkArg);
         free(linkArg);
      }
   }

   if (consumerInfo != NULL && ePrefix != NULL) {
      addImportNamespace(consumerInfo, ePrefix, ePrefix);
   }

   if (ePrefix != NULL) {
      free(ePrefix);
   }
   free(raw);
}

static bool compileModuleUnit(const char* inputAcPath, const char* outDir, const char* explicitCPath, bool emitLineDirectives, BuildGraph* graph, StringList* parentHeaderIncludes, ModuleInfo* consumerInfo) {
   char* canonical = realpath(inputAcPath, NULL);
   if (canonical == NULL) {
      fprintf(stderr, "Failed to resolve file: %s\n", inputAcPath);
      return false;
   }

   char* stem = getBaseStem(canonical);
   char* eFileName = buildWithSuffix(stem, ".e");
   char* eOutPath = joinDirAndFile(outDir, eFileName);

   if (containsStr((&graph->visitedPaths), canonical)) {
      if (fileExists(eOutPath)) {
         parseInterfaceFile(eOutPath, outDir, emitLineDirectives, graph, parentHeaderIncludes, consumerInfo);
      }
      free(eOutPath);
      free(eFileName);
      free(stem);
      free(canonical);
      return true;
   }

   addOwned((&graph->visitedPaths), canonical);

   char* bufferStart = loadWithBrings(canonical);
   if (bufferStart == NULL) {
      fprintf(stderr, "Failed to load file: %s\n", canonical);
      free(eOutPath);
      free(eFileName);
      free(stem);
      return false;
   }

   LineList lines = tokenize(bufferStart);
   transform((&lines));

   ModuleInfo modInfo = makeModuleInfo();
   collectModuleInfo(&lines, &modInfo);

   StringList importedHeaders = makeStringList();

   /// Recursively process all 'import' statements first
   for (int i = 0; i < lines.count; i++) {
      Line line = lines.items[i];
      if (line.isBlank || line.count == 0 || line.tokens[0].type != TOK_KW_IMPORT) {
         continue;
      }
      if (line.depth != 0) {
         fprintf(stderr, "%s:%d: 'import' is only allowed at the root level.\n", canonical, line.srcLine);
         exit(1);
      }

      char* rawTarget = extractImportTargetFromLine((&line));
      if (rawTarget == NULL) {
         fprintf(stderr, "%s:%d: Invalid import target.\n", canonical, line.srcLine);
         exit(1);
      }

      char* resolvedTarget = resolveImportTarget(canonical, rawTarget);
      if (resolvedTarget == NULL) {
         fprintf(stderr, "%s:%d: Could not find imported module '%s' (.ac or .e).\n", canonical, line.srcLine, rawTarget);
         free(rawTarget);
         exit(1);
      }
      free(rawTarget);

      int targetLen = (int)strlen(resolvedTarget);
      if (targetLen > 2 && memcmp(resolvedTarget + targetLen - 2, ".e", 2) == 0) {
         parseInterfaceFile(resolvedTarget, outDir, emitLineDirectives, graph, &importedHeaders, &modInfo);
      }
      else {
         if (!compileModuleUnit(resolvedTarget, outDir, NULL, emitLineDirectives, graph, &importedHeaders, &modInfo)) {
            free(resolvedTarget);
            freeAllStrings((&importedHeaders));
            freeModuleInfo((&modInfo));
            freeAll((&lines));
            free(bufferStart);
            free(eOutPath);
            free(eFileName);
            free(stem);
            return false;
         }
      }

      free(resolvedTarget);
   }

   /// Determine output paths for .c and .h
   char* cOutPath = NULL;
   if (explicitCPath != NULL) {
      cOutPath = copyCString(explicitCPath);
   }
   else {
      char* cFileName = buildWithSuffix(stem, ".c");
      cOutPath = joinDirAndFile(outDir, cFileName);
      free(cFileName);
   }

   char* hFileName = buildWithSuffix(stem, ".h");
   char* hOutPath = joinDirAndFile(outDir, hFileName);

   FILE* outC = fopen(cOutPath, "wb");
   if (outC == NULL) {
      perror(cOutPath);
      free(cOutPath);
      free(hOutPath);
      free(eOutPath);
      free(hFileName);
      free(eFileName);
      freeAllStrings((&importedHeaders));
      freeModuleInfo((&modInfo));
      freeAll((&lines));
      free(bufferStart);
      free(stem);
      return false;
   }

   FILE* outH = NULL;
   FILE* outE = NULL;
   const char* selfHeaderInclude = NULL;

   if (modInfo.hasExports) {
      outH = fopen(hOutPath, "wb");
      if (outH == NULL) {
         perror(hOutPath);
         fclose(outC);
         exit(1);
      }
      outE = fopen(eOutPath, "wb");
      if (outE == NULL) {
         perror(eOutPath);
         fclose(outC);
         fclose(outH);
         exit(1);
      }

      fprintf(outE, "// Generated by Arc-C\n");
      fprintf(outE, "header \"%s\"\n", hFileName);
      selfHeaderInclude = hFileName;
   }

   for (int h = 0; h < importedHeaders.count; h++) {
      fprintf(outC, "#include %s\n", importedHeaders.items[h]);
   }
   if (importedHeaders.count > 0) {
      fputc('\n', outC);
   }

   emitModule(&lines, outC, outH, outE, selfHeaderInclude, &importedHeaders, &modInfo, emitLineDirectives);

   fclose(outC);
   if (outH != NULL) {
      fclose(outH);
   }
   if (outE != NULL) {
      fclose(outE);
   }

   addUniqueCopy((&graph->cFiles), cOutPath);


   bool ok = !modInfo.hadError;
   if (!ok) {
      remove(cOutPath);
      if (outH != NULL) {
         remove(hOutPath);
      }
      if (outE != NULL) {
         remove(eOutPath);
      }
   }
   else {
      addUniqueCopy((&graph->cFiles), cOutPath);

      if (consumerInfo != NULL && modInfo.modPrefix != NULL) {
         addImportNamespace(consumerInfo, modInfo.modPrefix, modInfo.modPrefix);
      }

      if (parentHeaderIncludes != NULL && outH != NULL) {
         char* quotedHdr = malloc(strlen(hFileName) + 3);
         if (quotedHdr == NULL) {
            exit(1);
         }
         sprintf(quotedHdr, "\"%s\"", hFileName);
         addUniqueCopy(parentHeaderIncludes, quotedHdr);
         free(quotedHdr);
      }
   }

   free(cOutPath);
   free(hOutPath);
   free(eOutPath);
   free(hFileName);
   free(eFileName);
   freeAllStrings((&importedHeaders));
   freeModuleInfo((&modInfo));
   freeAll((&lines));
   free(bufferStart);
   free(stem);
   return true;
}

static void appendStr(TextBuffer* self, const char* str) {
   appendSlice(self, str, (int)strlen(str));
}

static void appendQuoted(TextBuffer* self, const char* str) {
   appendChar(self, '"');
   int len = (int)strlen(str);
   for (int i = 0; i < len; i++) {
      if (str[i] == '"') {
         appendChar(self, '\\');
      }
      appendChar(self, str[i]);
   }
   appendChar(self, '"');
}

static bool hasSpaces(const char* str) {
   int len = (int)strlen(str);
   for (int i = 0; i < len; i++) {
      if (str[i] == ' ' || str[i] == '\t') {
         return true;
      }
   }
   return false;
}

static bool endsWith(const char* str, const char* suffix) {
   int strLen = (int)strlen(str);
   int sufLen = (int)strlen(suffix);
   if (strLen < sufLen) {
      return false;
   }
   return memcmp(str + (strLen - sufLen), suffix, (size_t)sufLen) == 0;
}

static char* extractParentDir(const char* filePath) {
   int len = (int)strlen(filePath);
   int lastSlash = -1;
   for (int i = 0; i < len; i++) {
      if (filePath[i] == '/' || filePath[i] == '\\') {
         lastSlash = i;
      }
   }

   if (lastSlash < 0) {
      return copyCString("");
   }

   char* dir = malloc((size_t)(lastSlash + 1));
   if (dir == NULL) {
      fprintf(stderr, "Out of memory extracting parent directory.\n");
      exit(1);
   }

   memcpy(dir, filePath, (size_t)lastSlash);
   dir[lastSlash] = '\0';
   return dir;
}

static char* deriveDefaultCPath(const char* inputPath) {
   int len = (int)strlen(inputPath);
   int lastSlash = -1;
   int lastDot = -1;

   for (int i = 0; i < len; i++) {
      if (inputPath[i] == '/' || inputPath[i] == '\\') {
         lastSlash = i;
      }
      else if (inputPath[i] == '.') {
         lastDot = i;
      }
   }

   int stemLen = len;
   if (lastDot > lastSlash) {
      stemLen = lastDot;
   }

   char* outPath = malloc((size_t)(stemLen + 3));
   if (outPath == NULL) {
      fprintf(stderr, "Out of memory building output path.\n");
      exit(1);
   }

   memcpy(outPath, inputPath, (size_t)stemLen);
   memcpy(outPath + stemLen, ".c", 3);
   return outPath;
}

static char* buildTempPath(const char* basePath, const char* suffix) {
   int len = (int)strlen(basePath);
   int sufLen = (int)strlen(suffix);

   char* tmpPath = malloc((size_t)(len + sufLen + 1));
   if (tmpPath == NULL) {
      fprintf(stderr, "Out of memory building temp path.\n");
      exit(1);
   }

   memcpy(tmpPath, basePath, (size_t)len);
   memcpy(tmpPath + len, suffix, (size_t)(sufLen + 1));
   return tmpPath;
}

static const char* resolveCCompiler(const char* cliCompiler) {
   if (cliCompiler != NULL && cliCompiler[0] != '\0') {
      return cliCompiler;
   }

   const char* envCompiler = getenv("CC");
   if (envCompiler != NULL && envCompiler[0] != '\0') {
      return envCompiler;
   }

   #if (defined(_WIN32))
   return "cl";
   #else
   return "cc";
   #endif
}

static bool isMSVCCompiler(const char* compilerPath) {
   int len = (int)strlen(compilerPath);
   int baseStart = 0;
   for (int i = 0; i < len; i++) {
      if (compilerPath[i] == '/' || compilerPath[i] == '\\') {
         baseStart = i + 1;
      }
   }

   const char* base = compilerPath + baseStart;
   int baseLen = len - baseStart;
   if (sliceEquals(base, baseLen, "cl")) {
      return true;
   }
   if (sliceEquals(base, baseLen, "cl.exe")) {
      return true;
   }
   if (sliceEquals(base, baseLen, "CL")) {
      return true;
   }
   if (sliceEquals(base, baseLen, "CL.EXE")) {
      return true;
   }
   return false;
}

static const char* getTempDir() {
   const char* tmp = getenv("TMPDIR");
   if (tmp != NULL && tmp[0] != '\0') {
      return tmp;
   }
   tmp = getenv("TEMP");
   if (tmp != NULL && tmp[0] != '\0') {
      return tmp;
   }
   #if (defined(_WIN32))
   return ".";
   #else
   return "/tmp";
   #endif
}

static int invokeCCompilerMulti(const char* compiler, StringList* cFiles, const char* exeOutPath, const char* tempObjPath, StringList* graphFlags, char** extraFlags, int extraFlagCount) {
   TextBuffer cmd = makeTextBuffer();

   if (hasSpaces(compiler)) {
      appendQuoted((&cmd), compiler);
   }
   else {
      appendStr((&cmd), compiler);
   }

   if (isMSVCCompiler(compiler)) {
      appendStr((&cmd), " /nologo");
      if (exeOutPath == NULL) {
         appendStr((&cmd), " /Zs");
      }
      for (int i = 0; i < cFiles->count; i++) {
         appendChar((&cmd), ' ');
         appendQuoted((&cmd), cFiles->items[i]);
      }
      if (exeOutPath != NULL) {
         appendStr((&cmd), " /Fe:");
         appendQuoted((&cmd), exeOutPath);
         appendStr((&cmd), " /Fo:");
         appendQuoted((&cmd), tempObjPath);
      }
   }
   else {
      if (exeOutPath == NULL) {
         appendStr((&cmd), " -fsyntax-only");
      }
      for (int i = 0; i < cFiles->count; i++) {
         appendChar((&cmd), ' ');
         appendQuoted((&cmd), cFiles->items[i]);
      }
      if (exeOutPath != NULL) {
         appendStr((&cmd), " -o ");
         appendQuoted((&cmd), exeOutPath);
      }
   }

   for (int i = 0; i < graphFlags->count; i++) {
      appendChar((&cmd), ' ');
      if (hasSpaces(graphFlags->items[i])) {
         appendQuoted((&cmd), graphFlags->items[i]);
      }
      else {
         appendStr((&cmd), graphFlags->items[i]);
      }
   }

   for (int i = 0; i < extraFlagCount; i++) {
      appendChar((&cmd), ' ');
      if (hasSpaces(extraFlags[i])) {
         appendQuoted((&cmd), extraFlags[i]);
      }
      else {
         appendStr((&cmd), extraFlags[i]);
      }
   }

   int status = system(cmd.data);
   free(cmd.data);
   return status;
}



static void printUsage() {
   fprintf(stderr, "Usage: arcc <file.ac> [-o <out|out.c> | --check] [--cc <compiler>] [c-flags...]\n");
}

static bool fileBringsTarget(const char* candidateFile, const char* candidateDir, const char* targetReal) {
   FILE* f = fopen(candidateFile, "rb");
   if (f == NULL) {
      return false;
   }

   char line[1024];
   while (fgets(line, 1024, f) != NULL) {
      char* p = line;
      while (*p == ' ' || *p == '\t') {
         p += 1;
      }
      if (strncmp(p, "bring", 5) == 0 && (p[5] == ' ' || p[5] == '\t')) {
         char* q1 = strchr(p + 5, '"');
         if (q1 != NULL) {
            char* q2 = strchr(q1 + 1, '"');
            if (q2 != NULL) {
               int relLen = (int)(q2 - (q1 + 1));
               char relPath[512];
               if (relLen > 0 && relLen < 512) {
                  memcpy(relPath, q1 + 1, (size_t)relLen);
                  relPath[relLen] = '\0';
                  char* joined = joinDirAndFile(candidateDir, relPath);
                  char resolvedBuf[4096];
                  bool matched = false;
                  #if (!defined(_WIN32))
                  if (realpath(joined, resolvedBuf) != NULL && strcmp(resolvedBuf, targetReal) == 0) {
                     matched = true;
                  }
                  #endif
                  free(joined);
                  if (matched) {
                     fclose(f);
                     return true;
                  }
               }
            }
         }
      }
   }

   fclose(f);
   return false;
}

static bool scanDirForBringHost(const char* dirPath, const char* targetReal, char* outHost) {
   if (dirPath == NULL || dirPath[0] == '\0') {
      return false;
   }
   #if (defined(_WIN32))
   return false;
   #else
   DIR* dir = opendir(dirPath);
   if (dir == NULL) {
      return false;
   }
   struct dirent* ent = readdir(dir);
   while (ent != NULL) {
      const char* name = ent->d_name;
      size_t len = strlen(name);
      if (len > 3 && strcmp(name + len - 3, ".ac") == 0) {
         char* candidate = joinDirAndFile(dirPath, name);
         if (fileBringsTarget(candidate, dirPath, targetReal)) {
            snprintf(outHost, 4096, "%s", candidate);
            free(candidate);
            closedir(dir);
            return true;
         }
         free(candidate);
      }
      ent = readdir(dir);
   }
   closedir(dir);
   return false;
   #endif
}

static void resolveBringRoot(const char* inputPath, char* outRoot) {
   snprintf(outRoot, 4096, "%s", inputPath);
   #if (!defined(_WIN32))
   char currentReal[4096];
   if (realpath(inputPath, currentReal) == NULL) {
      return;
   }
   snprintf(outRoot, 4096, "%s", currentReal);

   int hops = 0;
   while (hops < 16) {
      char* dir = extractParentDir(currentReal);
      char hostBuf[4096];
      bool found = scanDirForBringHost(dir, currentReal, hostBuf);
      if (!found && dir[0] != '\0') {
         char* parentDir = extractParentDir(dir);
         if (parentDir[0] != '\0' && strcmp(parentDir, dir) != 0) {
            found = scanDirForBringHost(parentDir, currentReal, hostBuf);
         }
         free(parentDir);
      }
      free(dir);
      if (!found) {
         break;
      }
      if (realpath(hostBuf, currentReal) == NULL) {
         snprintf(outRoot, 4096, "%s", hostBuf);
         break;
      }
      snprintf(outRoot, 4096, "%s", currentReal);
      hops += 1;
   }
   #endif
}

int main(int argc, char** argv) {
   if (argc < 2) {
      printUsage();
      return 1;
   }

   const char* inputPath = NULL;
   const char* outputPath = NULL;
   const char* cliCompiler = NULL;

   bool checkOnly = false;

   char** extraFlags = malloc(sizeof(char*) * (size_t)argc);
   if (extraFlags == NULL) {
      fprintf(stderr, "Out of memory allocating CLI flags.\n");
      return 1;
   }
   int extraFlagCount = 0;

   for (int i = 1; i < argc; i++) {
      const char* arg = argv[i];
      if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
         printUsage();
         free(extraFlags);
         return 0;
      }
      else if (strcmp(arg, "--check") == 0) {
         checkOnly = true;
      }
      else if (strcmp(arg, "-o") == 0) {
         if (i + 1 >= argc) {
            fprintf(stderr, "Missing output path after -o.\n");
            free(extraFlags);
            return 1;
         }
         i += 1;
         outputPath = argv[i];
      }
      else if (strcmp(arg, "--cc") == 0) {
         if (i + 1 >= argc) {
            fprintf(stderr, "Missing compiler name after --cc.\n");
            free(extraFlags);
            return 1;
         }
         i += 1;
         cliCompiler = argv[i];
      }
      else if (inputPath == NULL && arg[0] != '-') {
         inputPath = arg;
      }
      else {
         extraFlags[extraFlagCount] = argv[i];
         extraFlagCount += 1;
      }
   }

   if (inputPath == NULL) {
      printUsage();
      free(extraFlags);
      return 1;
   }

   BuildGraph graph = makeBuildGraph();

   /// Mode 0: Syntax & type check only (--check) with #line diagnostics
   if (checkOnly) {
      char checkTarget[4096];
      resolveBringRoot(inputPath, checkTarget);

      const char* tmpDir = getTempDir();
      TextBuffer tmpInc = makeTextBuffer();
      appendSlice((&tmpInc), "-I", 2);
      appendStr((&tmpInc), tmpDir);
      addUniqueCopy((&graph.ccFlags), tmpInc.data);
      free(tmpInc.data);

      char* inputDir = extractParentDir(checkTarget);
      if (inputDir[0] != '\0') {
         TextBuffer srcInc = makeTextBuffer();
         appendSlice((&srcInc), "-I", 2);
         appendStr((&srcInc), inputDir);
         addUniqueCopy((&graph.ccFlags), srcInc.data);
         free(srcInc.data);
      }

      char* tempCPath = joinDirAndFile(tmpDir, "arcc_check.tmp.c");
      if (!compileModuleUnit(checkTarget, tmpDir, tempCPath, true, &graph, NULL, NULL)) {
         remove(tempCPath);
         free(tempCPath);
         free(inputDir);
         freeGraph((&graph));
         free(extraFlags);
         return 1;
      }

      const char* compiler = resolveCCompiler(cliCompiler);
      int ccStatus = invokeCCompilerMulti(compiler, &graph.cFiles, NULL, NULL, &graph.ccFlags, extraFlags, extraFlagCount);

      remove(tempCPath);
      free(tempCPath);
      free(inputDir);
      freeGraph((&graph));
      free(extraFlags);
      if (ccStatus != 0) {
         return 1;
      }
      return 0;
   }

   /// Mode 1: Default output (<input>.c) or explicit .c target (-o foo.c)
   if (outputPath == NULL || endsWith(outputPath, ".c")) {
      char* ownedCPath = NULL;
      const char* targetCPath = outputPath;
      if (targetCPath == NULL) {
         ownedCPath = deriveDefaultCPath(inputPath);
         targetCPath = ownedCPath;
      }

      char* outDir = extractParentDir(targetCPath);
      if (outDir[0] != '\0') {
         TextBuffer incFlag = makeTextBuffer();
         appendSlice((&incFlag), "-I", 2);
         appendStr((&incFlag), outDir);
         addUniqueCopy((&graph.ccFlags), incFlag.data);
         free(incFlag.data);
      }

      bool ok = compileModuleUnit(inputPath, outDir, targetCPath, false, &graph, NULL, NULL);

      free(outDir);
      if (ownedCPath != NULL) {
         free(ownedCPath);
      }
      freeGraph((&graph));
      free(extraFlags);
      if (!ok) {
         return 1;
      }
      return 0;
   }

   /// Mode 2: Executable output (-o <exe>) via resolved C compiler
   char* outDir = extractParentDir(outputPath);
   if (outDir[0] != '\0') {
      TextBuffer incFlag = makeTextBuffer();
      appendSlice((&incFlag), "-I", 2);
      appendStr((&incFlag), outDir);
      addUniqueCopy((&graph.ccFlags), incFlag.data);
      free(incFlag.data);
   }

   char* tempCPath = buildTempPath(outputPath, ".arcc.tmp.c");
   char* tempObjPath = buildTempPath(outputPath, ".arcc.tmp.obj");

   if (!compileModuleUnit(inputPath, outDir, tempCPath, true, &graph, NULL, NULL)) {
      free(outDir);
      free(tempCPath);
      free(tempObjPath);
      freeGraph((&graph));
      free(extraFlags);
      return 1;
   }

   const char* compiler = resolveCCompiler(cliCompiler);
   int ccStatus = invokeCCompilerMulti(compiler, &graph.cFiles, outputPath, tempObjPath, &graph.ccFlags, extraFlags, extraFlagCount);

   remove(tempCPath);
   remove(tempObjPath);
   free(outDir);
   free(tempCPath);
   free(tempObjPath);
   freeGraph((&graph));
   free(extraFlags);

   if (ccStatus != 0) {
      return 1;
   }
   return 0;
}
