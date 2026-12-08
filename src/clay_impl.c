/*
 * clay_impl.c - the single translation unit that compiles Clay.
 *
 * Clay is a single-header library in the stb style: exactly one .c file in the
 * program defines CLAY_IMPLEMENTATION. Keeping it here means every other file
 * can include "clay.h" for the types without pulling in the implementation.
 */
#define CLAY_IMPLEMENTATION
#include "clay.h"
