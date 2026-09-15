/**
 * jpeg_utils.h - JPEG 工具函数接口声明
 */
#ifndef JPEG_UTILS_H
#define JPEG_UTILS_H

#include "pxdedup.h"

int jpeg_decode_to_pixels(const uint8_t *data, size_t data_len, image_t **image_out);
int jpeg_decode_file_to_pixels(const char *filepath, image_t **image_out);
int jpeg_extract_head(const uint8_t *data, size_t data_len,
                      uint8_t **head_out, size_t *head_len_out);
int estimate_jpeg_quality(const uint8_t *raw_data, size_t raw_size, int *q_out);
int derive_compress_q(int quality_Q);
int jpeg_encode_pixels_with_quality(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                    int w, int h, int cw, int ch,
                                    const uint8_t *jpeg_head, size_t jpeg_head_len,
                                    int quality, int include_head,
                                    uint8_t **out_data, size_t *out_len);
int jpeg_decode_regions(const uint8_t *data, size_t data_len,
                        const jpeg_region_t *regions, int nregions,
                        int *skipped_out);

#endif /* JPEG_UTILS_H */
