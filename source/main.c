// Sync 3DS - one tap: export PTM PlayHistory.dat and send it to the notebook.
//
// Read-only on the console: opens the PTM system save (0x00010022), reads
// PlayHistory.dat, always saves a copy to sdmc:/3ds-sync/, and if
// sdmc:/3ds-sync/config.txt has host=<notebook IP>, POSTs the file there.
// Every step is logged to the screen and sdmc:/3ds-sync/log.txt so a
// failure on real hardware reports an exact error code.
#include <3ds.h>
#include <arpa/inet.h>
#include <errno.h>
#include <malloc.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include "qrcodegen.h"
#include "font12x16.h"
#include "page_html.h"

#define PTM_SAVE_ID 0x00010022
#define SOC_BUFFERSIZE 0x100000

static char logbuf[8192];
static long panel_events = 0;
static int download_done = 0;
static char panel_line1[64] = "";
static char panel_line2[64] = "";
static size_t loglen = 0;

static void logf_(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    size_t n = strlen(line);
    if (loglen + n < sizeof(logbuf) - 1) {
        memcpy(logbuf + loglen, line, n);
        loglen += n;
        logbuf[loglen] = 0;
    }
    gfxFlushBuffers();
    gfxSwapBuffers();
}

static void write_log(void) {
    FILE *f = fopen("sdmc:/3ds-sync/log.txt", "w");
    if (f) {
        fwrite(logbuf, 1, loglen, f);
        fclose(f);
    }
}

// Read play history via the ptm:plays service (the PTM system save itself
// cannot be opened while the PTM module is running). Returns a malloc'd
// buffer in PlayHistory.dat layout: u32 start_entry, u32 num_entries,
// then 12-byte entries in chronological order, so the notebook parser
// stays unchanged.
static u8 *read_play_history(u64 *out_size) {
    Result res = ptmPlaysInit();
    if (R_FAILED(res)) {
        logf_("ptmPlaysInit: 0x%08lX\n", res);
        return NULL;
    }
    s32 start_index = 0, num_events = 0;
    res = PTMPLAYS_GetPlayHistoryStart(&start_index);
    if (R_FAILED(res)) {
        logf_("GetPlayHistoryStart: 0x%08lX\n", res);
        ptmPlaysExit();
        return NULL;
    }
    res = PTMPLAYS_GetPlayHistorySize(&num_events);
    if (R_FAILED(res) || num_events < 0 || num_events > (s32)PTM_MAX_PLAY_EVENTS) {
        logf_("GetPlayHistorySize: 0x%08lX num=%ld\n", res, (long)num_events);
        ptmPlaysExit();
        return NULL;
    }
    panel_events = num_events;
    logf_("Historico: %ld eventos (inicio %ld)\n", (long)num_events,
          (long)start_index);

    u64 size = 8 + (u64)num_events * sizeof(PtmPlayEvent);
    u8 *buf = calloc(1, size ? size : 8);
    if (!buf) {
        logf_("calloc %llu falhou\n", (unsigned long long)size);
        ptmPlaysExit();
        return NULL;
    }
    u32 zero = 0, count = (u32)num_events;
    memcpy(buf, &zero, 4);
    memcpy(buf + 4, &count, 4);

    s32 done = 0;
    while (done < num_events) {
        s32 chunk = num_events - done;
        if (chunk > 4096) chunk = 4096;
        s32 ring_pos = (start_index + done) % (s32)PTM_MAX_PLAY_EVENTS;
        if (ring_pos + chunk > (s32)PTM_MAX_PLAY_EVENTS)
            chunk = (s32)PTM_MAX_PLAY_EVENTS - ring_pos;
        s32 end_index = 0;
        res = PTMPLAYS_GetPlayHistory(&end_index,
                                      (PtmPlayEvent *)(buf + 8) + done,
                                      ring_pos, chunk);
        if (R_FAILED(res)) {
            logf_("GetPlayHistory @%ld: 0x%08lX\n", (long)done, res);
            free(buf);
            ptmPlaysExit();
            return NULL;
        }
        done += chunk;
    }
    ptmPlaysExit();
    *out_size = size;
    return buf;
}

static int save_to_sd(const u8 *buf, u64 size) {
    FILE *f = fopen("sdmc:/3ds-sync/PlayHistory.dat", "wb");
    if (!f) {
        logf_("Nao consegui gravar no SD: %s\n", strerror(errno));
        return 0;
    }
    size_t written = fwrite(buf, 1, size, f);
    fclose(f);
    logf_("Copia no SD: %zu bytes\n", written);
    return written == size;
}

static void read_config(char *host, size_t host_size, int *port,
                        char *token, size_t token_size) {
    host[0] = 0;
    token[0] = 0;
    *port = 8765;
    FILE *f = fopen("sdmc:/3ds-sync/config.txt", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *value = eq + 1;
        value[strcspn(value, "\r\n")] = 0;
        if (!strcmp(line, "host")) strncpy(host, value, host_size - 1);
        else if (!strcmp(line, "port")) *port = atoi(value);
        else if (!strcmp(line, "token")) strncpy(token, value, token_size - 1);
    }
    fclose(f);
}

static int send_to_notebook(const char *host, int port, const char *token,
                            const u8 *buf, u64 size) {
    u32 *soc_buffer = memalign(0x1000, SOC_BUFFERSIZE);
    if (!soc_buffer) {
        logf_("memalign SOC falhou\n");
        return 0;
    }
    Result res = socInit(soc_buffer, SOC_BUFFERSIZE);
    if (R_FAILED(res)) {
        logf_("socInit: 0x%08lX\n", res);
        free(soc_buffer);
        return 0;
    }

    int ok = 0;
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        logf_("socket: %s\n", strerror(errno));
        goto done;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr(host);
    logf_("Conectando em %s:%d...\n", host, port);
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        logf_("connect: %s\n", strerror(errno));
        goto done;
    }
    char header[512];
    int hlen = snprintf(header, sizeof(header),
                        "POST /playhistory HTTP/1.0\r\n"
                        "Host: %s\r\n"
                        "Content-Type: application/octet-stream\r\n"
                        "Content-Length: %llu\r\n"
                        "X-Sync-Token: %s\r\n"
                        "\r\n",
                        host, (unsigned long long)size, token);
    if (send(sock, header, hlen, 0) != hlen) {
        logf_("send header: %s\n", strerror(errno));
        goto done;
    }
    u64 sent = 0;
    while (sent < size) {
        int chunk = send(sock, buf + sent, size - sent > 16384 ? 16384 : size - sent, 0);
        if (chunk <= 0) {
            logf_("send body: %s\n", strerror(errno));
            goto done;
        }
        sent += chunk;
    }
    char response[256] = {0};
    int n = recv(sock, response, sizeof(response) - 1, 0);
    if (n > 0) {
        logf_("Notebook respondeu: %.40s\n", response);
        ok = strstr(response, " 200") != NULL;
    } else {
        logf_("Sem resposta do notebook\n");
    }
done:
    if (sock >= 0) close(sock);
    socExit();
    free(soc_buffer);
    return ok;
}


// --- QR download server -------------------------------------------------
// The 3DS serves PlayHistory.dat over the local Wi-Fi and shows a QR code
// with the URL on the top screen, so the phone can download it directly,
// no SD card reading needed.
static int fb_width = 400;
static void fb_pixel(u8 *fb, int x, int y, u8 r, u8 g, u8 b) {
    if (x < 0 || x >= fb_width || y < 0 || y >= 240) return;
    u8 *p = fb + ((x * 240) + (239 - y)) * 3;
    p[0] = b; p[1] = g; p[2] = r;
}

static void fb_rect(u8 *fb, int x0, int y0, int x1, int y1,
                    u8 r, u8 g, u8 b) {
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) fb_pixel(fb, x, y, r, g, b);
}

static void fb_text(u8 *fb, int cx, int y, const char *text, int scale,
                    u8 r, u8 g, u8 b) {
    int w = (int)strlen(text) * 12 * scale;
    int x0 = cx - w / 2;
    for (int i = 0; text[i]; i++) {
        unsigned char c = text[i];
        if (c < 32 || c > 126) c = '?';
        for (int gy = 0; gy < 16; gy++)
            for (int gx = 0; gx < 12; gx++)
                if (font12x16[c - 32][gy] & (1 << (11 - gx)))
                    fb_rect(fb, x0 + (i * 12 + gx) * scale, y + gy * scale,
                            x0 + (i * 12 + gx + 1) * scale,
                            y + (gy + 1) * scale, r, g, b);
    }
}

static void draw_qr(const char *text) {
    gfxSetDoubleBuffering(GFX_TOP, false);
    static uint8_t qrcode[qrcodegen_BUFFER_LEN_MAX];
    static uint8_t temp[qrcodegen_BUFFER_LEN_MAX];
    if (!qrcodegen_encodeText(text, temp, qrcode, qrcodegen_Ecc_MEDIUM,
                              qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                              qrcodegen_Mask_AUTO, true))
        return;
    u16 fbw, fbh;
    u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fbw, &fbh);
    // Gengar purple background with a soft vertical gradient
    for (int y = 0; y < 240; y++) {
        u8 r = 24 + y / 12, g = 18, b = 38 + y / 8;
        fb_rect(fb, 0, y, 400, y + 1, r, g, b);
    }
    fb_text(fb, 200, 8, "SyncDex", 2, 255, 255, 255);
    fb_rect(fb, 150, 42, 250, 45, 255, 110, 180);
    // White card for the QR
    int n = qrcodegen_getSize(qrcode);
    int scale = 168 / (n + 8);
    if (scale < 2) scale = 2;
    int total = (n + 8) * scale;
    int ox = (400 - total) / 2, oy = 52 + (168 - total) / 2;
    fb_rect(fb, ox - 8, 48, ox + total + 8, 48 + 176, 255, 255, 255);
    for (int my = 0; my < n; my++)
        for (int mx = 0; mx < n; mx++) {
            if (!qrcodegen_getModule(qrcode, mx, my)) continue;
            fb_rect(fb, ox + (mx + 4) * scale, oy + (my + 4) * scale,
                    ox + (mx + 5) * scale, oy + (my + 5) * scale, 0, 0, 0);
        }
    fb_text(fb, 200, 224, "Escaneie com o celular", 1, 255, 180, 215);
    gfxFlushBuffers();
    gfxSwapBuffers();
}


static void draw_bottom(const char *status, int pct) {
    gfxSetDoubleBuffering(GFX_BOTTOM, false);
    u16 fbw, fbh;
    u8 *fb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fbw, &fbh);
    fb_width = 320;
    for (int y = 0; y < 240; y++) {
        u8 r = 24 + y / 14, g = 18, b = 38 + y / 10;
        fb_rect(fb, 0, y, 320, y + 1, r, g, b);
    }
    fb_text(fb, 160, 18, "SyncDex", 2, 255, 255, 255);
    fb_rect(fb, 110, 52, 210, 55, 255, 110, 180);
    char line[64];
    snprintf(line, sizeof(line), "%ld eventos lidos", panel_events);
    fb_text(fb, 160, 70, line, 1, 255, 180, 215);
    if (panel_line1[0]) fb_text(fb, 160, 90, panel_line1, 1, 255, 255, 255);
    if (panel_line2[0]) fb_text(fb, 160, 108, panel_line2, 1, 255, 180, 215);
    fb_text(fb, 160, 130, status, 1, 255, 255, 255);
    if (pct >= 0) {
        fb_rect(fb, 40, 152, 280, 168, 50, 38, 74);
        fb_rect(fb, 40, 152, 40 + 240 * pct / 100, 168, 255, 110, 180);
        snprintf(line, sizeof(line), "%d%%", pct);
        fb_text(fb, 160, 176, line, 1, 255, 255, 255);
    }
    fb_text(fb, 160, 216, "START para sair", 1, 170, 160, 190);
    fb_width = 400;
    gfxFlushBuffers();
    gfxSwapBuffers();
}


static const char *known_name(u64 tid) {
    switch (tid) {
    case 0x0004000000055d00ULL: return "Pokemon X";
    case 0x0004000000055e00ULL: return "Pokemon Y";
    case 0x000400000011c400ULL: return "Pokemon Omega Ruby";
    case 0x000400000011c500ULL: return "Pokemon Alpha Sapphire";
    case 0x0004000000164800ULL: return "Pokemon Sun";
    case 0x0004000000175e00ULL: return "Pokemon Moon";
    case 0x00040000001b5000ULL: return "Pokemon Ultra Sun";
    case 0x00040000001b5100ULL: return "Pokemon Ultra Moon";
    default: return NULL;
    }
}

typedef struct { u32 hi, lo, extra; } PlayEvent;
static int cmp_event(const void *a, const void *b) {
    u32 ma = ((const PlayEvent *)a)->extra >> 4;
    u32 mb = ((const PlayEvent *)b)->extra >> 4;
    return ma < mb ? -1 : ma > mb;
}

static void compute_panel_stats(const u8 *buf, u64 size) {
    if (size < 8) return;
    u32 num;
    memcpy(&num, buf + 4, 4);
    PlayEvent *ev = malloc(num * sizeof(PlayEvent));
    if (!ev) return;
    u32 count = 0;
    for (u32 i = 0; i < num && 8 + (u64)i * 12 + 12 <= size; i++) {
        memcpy(&ev[count].hi, buf + 8 + i * 12, 4);
        memcpy(&ev[count].lo, buf + 8 + i * 12 + 4, 4);
        memcpy(&ev[count].extra, buf + 8 + i * 12 + 8, 4);
        count++;
    }
    qsort(ev, count, sizeof(PlayEvent), cmp_event);
    static u64 tids[512];
    static u32 totals[512], open_start[512], accumulated[512];
    static u8 is_open[512];
    int n = 0;
    time_t now = time(NULL);
    long today = (long)(now / 86400) - (long)(946684800 / 86400);
    u32 today_min = 0;
    // close_session as a block via goto-free helper macro
    for (u32 i = 0; i < count; i++) {
        u32 hi = ev[i].hi, type = ev[i].extra & 0xF, mins = ev[i].extra >> 4;
        u64 tid = ((u64)hi << 32) | ev[i].lo;
        int close_all = (hi == 0xFFFFFFFF);
        if (!close_all && (hi != 0x00040000 || (type & 2))) continue;
        for (int pass = 0; pass < (close_all ? n : 1); pass++) {
            int idx = -1;
            if (close_all) {
                idx = pass;
                if (!is_open[idx] && !accumulated[idx]) continue;
            } else {
                for (int j = 0; j < n; j++) if (tids[j] == tid) idx = j;
                if (idx < 0 && n < 512) {
                    idx = n++; tids[idx] = tid; totals[idx] = 0;
                    accumulated[idx] = 0; is_open[idx] = 0;
                }
                if (idx < 0) continue;
                int closing = type & 1, susp = type & 4;
                if (!closing && !susp) {          // launch
                    if (!is_open[idx]) { is_open[idx] = 1; open_start[idx] = mins; continue; }
                    // relaunch while open: fall through to close, then reopen
                } else if (!closing && susp) {    // resume
                    if (!is_open[idx]) { is_open[idx] = 1; open_start[idx] = mins; }
                    continue;
                } else if (closing && susp) {     // suspend to HOME
                    if (is_open[idx]) {
                        accumulated[idx] += mins - open_start[idx];
                        is_open[idx] = 0;
                    }
                    continue;
                }
                // quit, or relaunch-close
            }
            u32 m = accumulated[idx];
            accumulated[idx] = 0;
            if (is_open[idx]) { m += mins - open_start[idx]; is_open[idx] = 0; }
            if (m > 0 && m <= 720 && (long)(mins / 1440) <= today) {
                totals[idx] += m;
                if ((long)(mins / 1440) == today) today_min += m;
            }
            if (!close_all && !(type & 1)) { is_open[idx] = 1; open_start[idx] = mins; }
        }
    }
    free(ev);
    int best = -1;
    for (int j = 0; j < n; j++)
        if (best < 0 || totals[j] > totals[best]) best = j;
    long steps = -1;
    if (R_SUCCEEDED(ptmuInit())) {
        u16 hist[24] = {0};
        if (R_SUCCEEDED(PTMU_GetStepHistory(24, hist))) {
            steps = 0;
            for (int i = 0; i < 24; i++) steps += hist[i];
        }
        ptmuExit();
    }
    if (steps >= 0)
        snprintf(panel_line1, sizeof(panel_line1), "Hoje: %lu min Passos: %ld",
                 (unsigned long)today_min, steps);
    else
        snprintf(panel_line1, sizeof(panel_line1), "Hoje: %lu min",
                 (unsigned long)today_min);
    if (best >= 0) {
        const char *name = known_name(tids[best]);
        char code[32] = "";
        if (!name && R_SUCCEEDED(amInit())) {
            if (R_SUCCEEDED(AM_GetTitleProductCode(MEDIATYPE_SD, tids[best], code)) && code[0])
                name = code;
            amExit();
        }
        if (name && strncmp(name, "Pokemon ", 8) == 0) name += 8;
        if (name)
            snprintf(panel_line2, sizeof(panel_line2), "Top: %.14s %luh%02lu", name,
                     (unsigned long)(totals[best] / 60),
                     (unsigned long)(totals[best] % 60));
        else
            snprintf(panel_line2, sizeof(panel_line2), "Top: %08llx %luh",
                     (unsigned long long)(tids[best] & 0xFFFFFFFF),
                     (unsigned long)(totals[best] / 60));
    }
    logf_("%s | %s\n", panel_line1, panel_line2);
}

// Read-only save backup to sdmc:/SyncDex/saves/<titleid>/ (root files).
static int backup_saves(void) {
    int copied = 0, titles_ok = 0;
    if (R_FAILED(amInit())) return -1;
    u32 count = 0;
    AM_GetTitleCount(MEDIATYPE_SD, &count);
    if (count > 512) count = 512;
    u64 *ids = malloc(count * sizeof(u64));
    u32 read = 0;
    if (ids && R_SUCCEEDED(AM_GetTitleList(&read, MEDIATYPE_SD, count, ids))) {
        mkdir("sdmc:/SyncDex", 0777);
        mkdir("sdmc:/SyncDex/saves", 0777);
        for (u32 t = 0; t < read; t++) {
            if ((ids[t] >> 32) != 0x00040000) continue;
            u32 path_data[3] = {MEDIATYPE_SD, (u32)ids[t], (u32)(ids[t] >> 32)};
            FS_Archive arch;
            if (R_FAILED(FSUSER_OpenArchive(&arch, ARCHIVE_SAVEDATA,
                         fsMakePath(PATH_BINARY, path_data))))
                continue;
            Handle dir;
            if (R_SUCCEEDED(FSUSER_OpenDirectory(&dir, arch,
                            fsMakePath(PATH_ASCII, "/")))) {
                char destdir[128];
                snprintf(destdir, sizeof(destdir),
                         "sdmc:/SyncDex/saves/%016llx",
                         (unsigned long long)ids[t]);
                mkdir(destdir, 0777);
                int title_files = 0;
                while (1) {
                    FS_DirectoryEntry e;
                    u32 got = 0;
                    if (R_FAILED(FSDIR_Read(dir, &got, 1, &e)) || got == 0)
                        break;
                    if (e.attributes & FS_ATTRIBUTE_DIRECTORY) continue;
                    char name[64] = "";
                    for (int i = 0; i < 63 && e.name[i]; i++)
                        name[i] = e.name[i] < 128 ? (char)e.name[i] : '_';
                    char src[96], dst[224];
                    snprintf(src, sizeof(src), "/%s", name);
                    snprintf(dst, sizeof(dst), "%s/%s", destdir, name);
                    Handle f;
                    if (R_FAILED(FSUSER_OpenFile(&f, arch,
                                 fsMakePath(PATH_ASCII, src),
                                 FS_OPEN_READ, 0)))
                        continue;
                    u64 fsize = 0;
                    FSFILE_GetSize(f, &fsize);
                    u8 *data = malloc(fsize ? fsize : 1);
                    u32 br = 0;
                    if (data && R_SUCCEEDED(FSFILE_Read(f, &br, 0, data, fsize))) {
                        FILE *out = fopen(dst, "wb");
                        if (out) { fwrite(data, 1, br, out); fclose(out); copied++; title_files++; }
                    }
                    free(data);
                    FSFILE_Close(f);
                }
                FSDIR_Close(dir);
                if (title_files) titles_ok++;
            }
            FSUSER_CloseArchive(arch);
        }
    }
    free(ids);
    amExit();
    logf_("Backup saves: %d arquivos de %d jogos\n", copied, titles_ok);
    return copied;
}

static void qr_server(const u8 *buf, u64 size) {
    u32 *soc_buffer = memalign(0x1000, SOC_BUFFERSIZE);
    if (!soc_buffer || R_FAILED(socInit(soc_buffer, SOC_BUFFERSIZE))) {
        logf_("Nao consegui iniciar a rede.\n");
        free(soc_buffer);
        return;
    }
    struct in_addr ip;
    ip.s_addr = gethostid();
    char url[128];
    snprintf(url, sizeof(url), "http://%s:8765/",
             inet_ntoa(ip));
    if (ip.s_addr == 0) {
        logf_("Sem Wi-Fi conectado.\nConecta e abre de novo.\n");
        socExit();
        free(soc_buffer);
        return;
    }
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(8765);
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (srv < 0 || bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(srv, 2) < 0) {
        logf_("Servidor falhou: %s\n", strerror(errno));
        if (srv >= 0) close(srv);
        socExit();
        free(soc_buffer);
        return;
    }
    fcntl(srv, F_SETFL, fcntl(srv, F_GETFL, 0) | O_NONBLOCK);
    draw_qr(url);
    draw_bottom("Escaneie o QR (X: saves)", 0);
    logf_("\nEscaneia o QR da tela de cima\ncom o celular (mesmo Wi-Fi):\n%s\n\nEsperando download...\nSTART para sair\n", url);
    write_log();

    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        if (hidKeysDown() & KEY_X) {
            draw_bottom("Backup de saves...", -1);
            int n = backup_saves();
            char msg[64];
            snprintf(msg, sizeof(msg), "Backup: %d arquivos no SD", n);
            draw_bottom(msg, -1);
            write_log();
        }
        int client = accept(srv, NULL, NULL);
        if (client >= 0) {
            // Accepted socket may inherit O_NONBLOCK from the listener;
            // that made send() fail with EAGAIN after a few KB.
            fcntl(client, F_SETFL, fcntl(client, F_GETFL, 0) & ~O_NONBLOCK);
            char req[2048] = {0};
            int reqlen = 0;
            while (reqlen < (int)sizeof(req) - 1 &&
                   !strstr(req, "\r\n\r\n")) {
                int n = recv(client, req + reqlen,
                             sizeof(req) - 1 - reqlen, 0);
                if (n <= 0) break;
                reqlen += n;
            }
            int is_page = (strncmp(req, "GET / ", 6) == 0);
            int want_close = strstr(req, "dl=1") != NULL;
            const u8 *body = is_page ? page_html : buf;
            u64 body_size = is_page ? page_html_len : size;
            u64 offset = 0;
            char *range = strstr(req, "Range: bytes=");
            if (range) offset = strtoull(range + 13, NULL, 10);
            if (offset > body_size) offset = body_size;
            char header[384];
            int hlen;
            if (offset > 0) {
                hlen = snprintf(header, sizeof(header),
                                "HTTP/1.1 206 Partial Content\r\n"
                                "Content-Type: %s\r\n"
                                "%s"
                                "Accept-Ranges: bytes\r\n"
                                "Content-Range: bytes %llu-%llu/%llu\r\n"
                                "Content-Length: %llu\r\n\r\n",
                                is_page ? "text/html; charset=utf-8"
                                        : "application/octet-stream",
                                is_page ? "" : "Content-Disposition: attachment; filename=PlayHistory.dat\r\n",
                                (unsigned long long)offset,
                                (unsigned long long)(body_size - 1),
                                (unsigned long long)body_size,
                                (unsigned long long)(body_size - offset));
            } else {
                hlen = snprintf(header, sizeof(header),
                                "HTTP/1.1 200 OK\r\n"
                                "Content-Type: %s\r\n"
                                "%s"
                                "Accept-Ranges: bytes\r\n"
                                "Content-Length: %llu\r\n\r\n",
                                is_page ? "text/html; charset=utf-8"
                                        : "application/octet-stream",
                                is_page ? "" : "Content-Disposition: attachment; filename=PlayHistory.dat\r\n",
                                (unsigned long long)body_size);
            }
            send(client, header, hlen, 0);
            u64 sent = offset;
            u64 next_log = sent + 65536;
            while (sent < body_size) {
                int chunk = send(client, body + sent,
                                 body_size - sent > 4096 ? 4096 : body_size - sent, 0);
                if (chunk <= 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        svcSleepThread(20 * 1000 * 1000);
                        continue;
                    }
                    logf_("send falhou em %llu: %s\n",
                          (unsigned long long)sent, strerror(errno));
                    break;
                }
                sent += chunk;
                if (sent >= next_log) {
                    logf_("Enviando... %llu/%llu KB\n",
                          (unsigned long long)(sent / 1024),
                          (unsigned long long)(body_size / 1024));
                    next_log = sent + 65536;
                    if (!is_page) draw_bottom("Enviando...", (int)(sent * 100 / body_size));
                }
                svcSleepThread(5 * 1000 * 1000);
            }
            // Half-close and drain, so closing does not discard data
            // still sitting in the 3DS send buffer.
            if (!is_page && sent >= body_size)
                draw_bottom("Download completo!", 100);
            shutdown(client, SHUT_WR);
            fcntl(client, F_SETFL, fcntl(client, F_GETFL, 0) | O_NONBLOCK);
            char drain[512];
            logf_("Aguardando o celular confirmar...\n");
            for (int i = 0; i < 60; i++) {
                int n = recv(client, drain, sizeof(drain), 0);
                if (n == 0) break;
                hidScanInput();
                if (hidKeysDown() & KEY_START) break;
                svcSleepThread(50 * 1000 * 1000);
            }
            close(client);
            logf_("Enviado ate %llu de %llu bytes.\n",
                  (unsigned long long)sent, (unsigned long long)body_size);
            write_log();
            if (sent >= body_size && want_close) {
                logf_("Download completo! Fechando...\n");
                draw_bottom("Download completo!", 100);
                download_done = 1;
                write_log();
                svcSleepThread(2000 * 1000 * 1000LL);
                break;
            }
        }
        gfxFlushBuffers();
        gfxSwapBuffers();
        gspWaitForVBlank();
    }
    close(srv);
    socExit();
    free(soc_buffer);
}

int main(int argc, char **argv) {
    gfxInitDefault();
    draw_bottom("Lendo historico...", -1);
    mkdir("sdmc:/3ds-sync", 0777);

    logf_("\x1b[35mSyncDex\x1b[0m\n========\n");
    u64 size = 0;
    u8 *buf = read_play_history(&size);
    if (!buf) {
        logf_("\nFALHOU ao ler o historico.\nMe manda o codigo acima.\n");
    } else {
        logf_("Historico lido: %llu bytes\n", (unsigned long long)size);
        compute_panel_stats(buf, size);
        save_to_sd(buf, size);
        char host[64], token[128];
        int port;
        read_config(host, sizeof(host), &port, token, sizeof(token));
        if (host[0]) {
            if (send_to_notebook(host, port, token, buf, size))
                logf_("\nENVIADO. Pode fechar.\n");
            else
                logf_("\nEnvio falhou, mas a copia\nficou no SD.\n");
        } else {
            qr_server(buf, size);
        }
        free(buf);
    }
    write_log();
    if (!download_done) {
        if (!buf) draw_bottom("Falhou ao ler. START sai.", -1);
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            gspWaitForVBlank();
        }
    }
    gfxExit();
    return 0;
}
