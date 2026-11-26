/* Keep the last 8 KB of log text in RAM so it can be read over Wi-Fi at /log
 * (opening the USB serial port resets this board, so boot logs are otherwise lost). */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "esp_log.h"
#include "esp_heap_caps.h"

#define RING 8192
static char *s_buf;
static int s_w, s_full;
static vprintf_like_t s_prev;

static int ring_vprintf(const char *fmt, va_list ap)
{
    char line[200];
    va_list ap2; va_copy(ap2, ap);
    int n = vsnprintf(line, sizeof line, fmt, ap2);
    va_end(ap2);
    if (n > (int)sizeof line - 1) n = sizeof line - 1;
    for (int i = 0; i < n && s_buf; i++) { s_buf[s_w++] = line[i]; if (s_w == RING) { s_w = 0; s_full = 1; } }
    return s_prev ? s_prev(fmt, ap) : n;
}
void log_ring_start(void)
{
    s_buf = heap_caps_malloc(RING, MALLOC_CAP_SPIRAM);
    if (s_buf) s_prev = esp_log_set_vprintf(ring_vprintf);
}
int log_ring_dump(char *out, int n)
{
    if (!s_buf) return snprintf(out, n, "no log buffer\n");
    int w = 0;
    if (s_full) for (int i = s_w; i < RING && w < n - 1; i++) out[w++] = s_buf[i];
    for (int i = 0; i < s_w && w < n - 1; i++) out[w++] = s_buf[i];
    out[w] = 0;
    return w;
}
