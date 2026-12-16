/* SPDX-License-Identifier: MPL-2.0 */
/* PNG files for the replay host and the scene generator (stb_image, stb_image_write). */
#ifndef BRR_TOOLS_IMAGE_H
#define BRR_TOOLS_IMAGE_H
#include <stdint.h>

/* 0 on success. `rgba` is w x h RGBA8 rows. */
int img_write_png(const char* path, uint32_t w, uint32_t h, const uint8_t* rgba);
/* RGBA8 rows, or NULL. Free with img_free. */
uint8_t* img_read_png(const char* path, uint32_t* w, uint32_t* h);
void img_free(void* p);

#endif
