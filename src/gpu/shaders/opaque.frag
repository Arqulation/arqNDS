#version 450
#extension GL_GOOGLE_include_directive : require
// A pixel of one of gpu.c's opaque polygons, drawn without reading the pixel under it (polygon.glsl).

#define OPAQUE
#include "polygon.glsl"
