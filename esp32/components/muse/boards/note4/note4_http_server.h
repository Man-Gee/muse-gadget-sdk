/*
 * LAN HTTP Book Upload, Rich Markdown, Chat Export, Clock Sync & Wi-Fi OTA Portal
 *
 * Endpoints:
 *   GET  /                     Responsive HTML5 Desk Companion & OTA Web Portal
 *   PUT  /book                 Stream raw EPUB/TXT/MD to `/files/book.epub`
 *   POST /book                 Raw body upload alias for `/files/book.epub`
 *   GET  /api/status           JSON device, clock, standby, battery & book status
 *   GET  /api/books            JSON list of books in `/files` & `/files/books`
 *   PUT  /api/books?name=...   Stream named book into `/files/books/<name>`
 *   POST /api/books/select     Switch active book (`?name=...`)
 *   DELETE /api/books          Delete book (`?name=...`)
 *   POST /api/memo             Save & display Desk Sticky Memo (`/files/memo.txt`)
 *   POST /api/markdown         Push full-screen rich Markdown (`?title=...`)
 *   GET  /api/chat.md          Export multi-turn conversation history as Markdown
 *   POST /api/config           Sync clock epoch, timezone (`tz_min`), and standby
 *   POST /api/ota              Stream signed ESP32-S3 `homehub.bin` firmware update
 *   PUT  /api/ota              Alias for streaming signed `homehub.bin` OTA update
 *   GET  /api/screen.bmp       Download live 1bpp e-paper framebuffer as BMP
 */
#ifndef NOTE4_HTTP_SERVER_H_
#define NOTE4_HTTP_SERVER_H_

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t note4_http_server_register_events(void);
esp_err_t note4_http_server_start(void);
void note4_http_server_stop(void);
bool note4_http_server_is_running(void);
bool note4_http_get_lan_ip(char *out_ip, int max_len);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_HTTP_SERVER_H_ */
