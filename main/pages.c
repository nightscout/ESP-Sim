/* The page routes, in one place so registration order does not drift.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "pages.h"

#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"

/* The icon, which is also the logo in the pages' headers. Embedded without a
 * trailing NUL (EMBED_FILES), so its length is end - start. */
extern const char favicon_svg_start[] asm("_binary_favicon_svg_start");
extern const char favicon_svg_end[] asm("_binary_favicon_svg_end");

static esp_err_t get_favicon(httpd_req_t *req)
{
    httpd_resp_set_type(req, "image/svg+xml");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");
    return httpd_resp_send(req, favicon_svg_start, (ssize_t)(favicon_svg_end - favicon_svg_start));
}

/* The firmware's ELF hash: a page's bytes change only with the firmware. */
static const char *page_etag(void)
{
    static char tag[24];
    if (tag[0] == 0) {
        const uint8_t *h = esp_app_get_description()->app_elf_sha256;
        snprintf(tag, sizeof tag, "\"%02x%02x%02x%02x%02x%02x%02x%02x\"", h[0], h[1], h[2], h[3], h[4], h[5], h[6],
                 h[7]);
    }
    return tag;
}

esp_err_t pages_send_gz(httpd_req_t *req, const uint8_t *start, const uint8_t *end)
{
    const char *tag = page_etag();
    httpd_resp_set_hdr(req, "ETag", tag);
    /* no-cache: keep it, but ask each time; the answer is a 304 with no body. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    char seen[32];
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", seen, sizeof seen) == ESP_OK && strcmp(seen, tag) == 0) {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)start, (ssize_t)(end - start));
}

esp_err_t pages_register(httpd_handle_t server)
{
    /* /favicon.ico too: browsers ask for it unprompted, and without a route
     * it falls to the captive portal's catch-all (a 404, or the setup sheet
     * while the board is its own access point). */
    const httpd_uri_t icons[] = {
        {.uri = "/favicon.svg", .method = HTTP_GET, .handler = get_favicon},
        {.uri = "/favicon.ico", .method = HTTP_GET, .handler = get_favicon},
    };
    for (size_t i = 0; i < sizeof icons / sizeof icons[0]; i++) {
        esp_err_t err = httpd_register_uri_handler(server, &icons[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    esp_err_t err = settings_app_register(server);
    if (err != ESP_OK) {
        return err;
    }
    err = pump_app_register(server);
    if (err != ESP_OK) {
        return err;
    }
    /* captive_register() installs the wildcard catch-all, so it goes last. */
    return captive_register(server);
}
