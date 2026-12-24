#include "phys.h"

#line 1 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
#include <stdlib.h>


#line 5 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
/// Full exported struct layout
#line 10 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
/// Opaque exported handle (forward-declared in phys.h, defined below in phys.c)

struct phys_Body {
#line 14 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   phys_Vec2 pos;
};

#line 16 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
/// Private file-scoped helper (should stay static and stay out of .h / .e)
#line 17 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
static float clampVal(float v) {
#line 18 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   if (v > 100.0) {
      return 100.0;
   }
#line 19 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   return v;
}

#line 21 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
int phys_globalScale = 2;

#line 23 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
phys_Body* phys_createBody(float x, float y) {
#line 24 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   phys_Body* b = malloc(sizeof(phys_Body));
#line 25 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   b->pos.x = x;
#line 26 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   b->pos.y = y;
#line 27 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   return b;
}

#line 29 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
void phys_move(phys_Body* self, float dx, float dy) {
#line 30 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   self->pos.x = clampVal(self->pos.x + dx * phys_globalScale);
#line 31 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   self->pos.y = clampVal(self->pos.y + dy * phys_globalScale);
}

#line 33 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
phys_Vec2 phys_getPos(phys_Body* self) {
#line 34 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   return self->pos;
}

#line 36 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
void phys_destroyBody(phys_Body* b) {
#line 37 "/Users/aryzen/Projects/Arc-C/tests/phys.ac"
   free(b);
}
