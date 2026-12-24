#ifndef ARCC_phys_H
#define ARCC_phys_H

/// Full exported struct layout
typedef struct phys_Vec2 {
   float x;
   float y;
} phys_Vec2;

/// Opaque exported handle (forward-declared in phys.h, defined below in phys.c)
typedef struct phys_Body phys_Body;
extern int phys_globalScale;
phys_Body* phys_createBody(float x, float y);
void phys_move(phys_Body* self, float dx, float dy);
phys_Vec2 phys_getPos(phys_Body* self);
void phys_destroyBody(phys_Body* b);

#endif
