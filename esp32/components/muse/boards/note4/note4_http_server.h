/*
 * LAN HTTP Book Upload & Desk Companion Web Portal
 *
 * Kconfig-disableable (`CONFIG_NOTE4_UPLOAD_SERVER_ENABLED`).
 * Automatically starts when Wi-Fi obtains an IPv4 address and stops on
 * disconnect or device shutdown.
 *
 * Endpoints:
 *   GET  /                     Responsive HTML5 upload, library & memo portal
 *   PUT  /book                 Stream raw EPUB/TXT/MD to `/files/book.epub`
 *   POST /book                 Raw body upload alias for `/files/book.epub`
 *   GET  /api/status           JSON device, storage, battery & book status
 *   GET  /api/books            JSON list of books in `/files` & `/files/books`
 *   PUT  /api/books?name=...   Stream named book into `/files/books/<name>`
 *   POST /api/books/select     Switch active book (`?name=...`)
 *   DELETE /api/books          Delete book (`?name=...`)
 *   POST /api/memo             Save & display Desk Sticky Memo (`/files/memo.txt`)
 *   GET  /api/screen.bmp       Download live 1bpp e-paper framebuffer as BMP
 */
#ifndef NOTE4_HTTP_SERVER_H_
#define NOTE4_HTTP_SERVER_H_

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Register Wi-Fi IP event handlers so the LAN upload server starts/stops
 * automatically whenever Muse's Wi-Fi connects or disconnects.
 */
esp_err_t note4_http_server_register_events(void);

esp_err_t note4_http_server_start(void);
void note4_http_server_stop(void);
bool note4_http_server_is_running(void);

/**
 * Copy current IPv4 string (e.g. "192.168.1.42") into `out_ip` if connected;
 * returns true when connected with a valid IP.
 */
bool note4_http_get_lan_ip(char *out_ip, int max_len);

#ifdef __cplusplus
}
#endif

#endif  /* NOTE4_HTTP_SERVER_H_ */
