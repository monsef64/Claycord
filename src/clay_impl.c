/*
 * clay_impl.c - compiles the Clay implementation exactly once.
 *
 * Every other translation unit includes "clay.h" *without* CLAY_IMPLEMENTATION
 * to get the declarations; this file provides the definitions.
 */
#define CLAY_IMPLEMENTATION
#include "clay.h"
