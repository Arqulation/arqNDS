#version 450
#extension GL_GOOGLE_include_directive : require
// A pixel of one of gpu.c's plain polygons, which reads the pixel under it (polygon.glsl).

#define PLAIN
#include "polygon.glsl"
