/*
 * stb_impl.cpp - the single instantiation of stb_image_write.
 *
 * The client encodes PNG in exactly one place that is not a screenshot: copying
 * a picture to the clipboard (src/pngwrite.cpp writes the file format itself,
 * this is what the image cache uses when it needs an encoder). The font
 * rasteriser that used to live here went away with the Clay renderer - Slint
 * draws text.
 */
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO_DECLS
#include "stb_image_write.h"
