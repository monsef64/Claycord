/*
 * stb_impl.c - the PNG writer (stb_image_write) instantiated once.
 *
 * Claycord only needs PNG output for --screenshot and the render self-test;
 * the rest of stb_image_write is unused.
 */
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_TRUETYPE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO_DECLS
#include "stb_image_write.h"
#include "stb_truetype.h"
