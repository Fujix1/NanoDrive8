#ifndef QTMA_H
#define QTMA_H

#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Convert a QuickTime music track to SMF in the caller's file cache.
esp_err_t qtma_to_smf(uint8_t* cache, size_t* size, size_t capacity, bool* detected);

#ifdef __cplusplus
}
#endif

#endif
