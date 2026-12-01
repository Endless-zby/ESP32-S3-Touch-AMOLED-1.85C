// Decoder state goes to PSRAM: the voice session keeps internal RAM for
// Wi-Fi/TLS buffers (it runs with ~40 KB of internal heap left).
#include "helix_memory.h"
#include <stdlib.h>
#include "esp_heap_caps.h"

void *helix_malloc(int size) {
  void *p = heap_caps_malloc((size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = malloc((size_t)size);
  return p;
}

void helix_free(void *ptr) { free(ptr); }
