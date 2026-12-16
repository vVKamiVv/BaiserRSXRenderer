/* SPDX-License-Identifier: MPL-2.0 */
#include "image.h"

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

int img_write_png(const char* path, uint32_t w, uint32_t h, const uint8_t* rgba)
{
    return stbi_write_png(path, (int)w, (int)h, 4, rgba, (int)w * 4) ? 0 : -1;
}

uint8_t* img_read_png(const char* path, uint32_t* w, uint32_t* h)
{
    int x = 0, y = 0, n = 0;
    uint8_t* p = stbi_load(path, &x, &y, &n, 4);
    if (!p) return NULL;
    *w = (uint32_t)x;
    *h = (uint32_t)y;
    return p;
}

void img_free(void* p) { stbi_image_free(p); }
