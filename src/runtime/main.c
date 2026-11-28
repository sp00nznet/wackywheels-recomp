/*
 * Wacky Wheels recomp - host.
 *
 * WW.EXE's lifted code runs on pcrecomp's DOS/4GW host (runtime/dos32), which
 * answers DOS, DPMI, the BIOS, the VGA, the timer and the keyboard. This file
 * is the window around it (pcrecomp's presenter, runtime/present: F12 scaling,
 * F11 fullscreen, F9 color, F10 settings, the pad, wackywheels.ini), the frame
 * dos32 composes, the keyboard into it, and the switches test runs use.
 *
 *   wackywheels [--game DIR] [--headless] [--seconds S] [--shot S FILE]...
 *               [--keys "S:key,S:key,..."] [--log]
 *               [--scale MODE] [--look natural|vivid] [--fullscreen] [--windowed] [--gdi] [--no-pad]
 *
 * --keys presses a key at S seconds of guest time: enter space esc up down
 * left right ctrl alt shift tab y n f1..f10, 1..9, a..z; key+S holds it S seconds.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dos32.h"
#include "present/present.h"

extern const uint32_t recomp_image_base, recomp_image_size, recomp_image_stack, recomp_entry_va;
extern const uint8_t recomp_image[];

static dos32_config cfg;
static int headless;
static double seconds;
static volatile LONG exit_code;

/* ---- test runs ------------------------------------------------------------ */

typedef struct { double at; char what[MAX_PATH]; } due_t;
static due_t shots[16], keys[64];
static int nshots, nkeys, ishot, ikey, held_key;
static double release_at;
static uint32_t frame[1280 * 1024];

static int key_code(const char* k) {
    static const struct { const char* n; int sc; } t[] = {
        {"enter",0x1C},{"space",0x39},{"esc",0x01},{"up",0xE048},{"down",0xE050},
        {"left",0xE04B},{"right",0xE04D},{"ctrl",0x1D},{"alt",0x38},{"shift",0x2A},
        {"tab",0x0F},{"y",0x15},{"n",0x31},{"f1",0x3B},{"f2",0x3C},{"f3",0x3D},{"f4",0x3E},
        {"f5",0x3F},{"f6",0x40},{"f7",0x41},{"f8",0x42},{"f9",0x43},{"f10",0x44}};
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) if (!_stricmp(k, t[i].n)) return t[i].sc;
    if (k[0] == '0' && k[1] == 'x') return (int)strtol(k, NULL, 16);   /* a raw scancode */
    if (k[0] >= '1' && k[0] <= '9' && !k[1]) return 0x02 + (k[0] - '1');
    if (k[0] && !k[1]) {
        static const char row[] = "qwertyuiop\0\0\0\0asdfghjkl\0\0\0\0\0zxcvbnm";
        const char* p = memchr(row, k[0] | 0x20, sizeof row);
        if (p) return 0x10 + (int)(p - row);
    }
    return 0;
}

static void write_bmp(const char* path) {
    int w, h;
    if (!dos32_frame(frame, 1280, 1024, &w, &h)) { printf("[shot] no graphics mode yet (mode %02X)\n", dos32_video_mode()); return; }
    FILE* f = fopen(path, "wb");
    if (!f) return;
    uint32_t stride = ((uint32_t)w * 3 + 3) & ~3u, size = stride * h;
    BITMAPINFOHEADER bh = { sizeof bh, w, h, 1, 24, BI_RGB };
    BITMAPFILEHEADER fh = { 0x4D42, sizeof fh + sizeof bh + size, 0, 0, sizeof fh + sizeof bh };
    fwrite(&fh, sizeof fh, 1, f);
    fwrite(&bh, sizeof bh, 1, f);
    uint8_t* row = calloc(1, stride);
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) {
            uint32_t p = frame[y * w + x];
            row[x * 3] = (uint8_t)p; row[x * 3 + 1] = (uint8_t)(p >> 8); row[x * 3 + 2] = (uint8_t)(p >> 16);
        }
        fwrite(row, stride, 1, f);
    }
    free(row);
    fclose(f);
    printf("[shot] %dx%d mode %02X -> %s\n", w, h, dos32_video_mode(), path);
}

/* At every retrace: what is due. */
static LARGE_INTEGER qpf, qp0;
static double now_s(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)(t.QuadPart - qp0.QuadPart) / qpf.QuadPart;
}

static void on_retrace(void) {
    double t = now_s();
    while (ishot < nshots && t >= shots[ishot].at) write_bmp(shots[ishot++].what);
    if (held_key && t >= release_at) { dos32_key(held_key, 0); held_key = 0; }
    while (!held_key && ikey < nkeys && t >= keys[ikey].at) {
        char* hold = strchr(keys[ikey].what, '+');   /* key+S: hold it S seconds */
        double dur = hold ? (*hold = 0, atof(hold + 1)) : 0.15;
        int sc = key_code(keys[ikey].what);
        printf("[keys] %.1fs %s\n", t, keys[ikey].what);
        ikey++;
        if (sc) { dos32_key(sc, 1); held_key = sc; release_at = t + dur; }
    }
    if (seconds > 0 && t >= seconds) { printf("[ww] %.0f s: done\n", seconds); dos32_quit = 1; }
}

static int parse_due(const char* s, due_t* d, int n, int max) {
    while (s && *s && n < max) {
        char* end;
        d[n].at = strtod(s, &end);
        if (*end != ':') break;
        s = end + 1;
        int k = 0;
        while (*s && *s != ',' && k < MAX_PATH - 1) d[n].what[k++] = *s++;
        d[n].what[k] = 0;
        n++;
        if (*s == ',') s++;
    }
    return n;
}

/* ---- the window: pcrecomp's presenter --------------------------------------- */

static uint32_t* shown;          /* dos32's screen through the palette, on the heap */
static int shown_w = 320, shown_h = 200;

static int ww_frame(present_frame* f) {
    int w, h;
    if (!shown && !(shown = calloc(1280 * 1024, 4))) return 0;
    if (dos32_frame(shown, 1280, 1024, &w, &h)) { shown_w = w; shown_h = h; }
    memset(f, 0, sizeof *f);
    f->px = shown; f->w = shown_w; f->h = shown_h; f->bpp = 32;
    f->aspect_w = 4; f->aspect_h = 3;   /* the VGA's modes on a 4:3 monitor */
    return 1;
}

/* The pad (pcrecomp's mapper, controller.ini beside the exe) as the keyboard:
 * the stick, the D-pad and the triggers drive (the arrows), A fires (Ctrl),
 * B is the hand-brake (Alt), Start and Back are Enter and Esc in the menus. */
#define PAD_KEYS "; Wacky Wheels' Xbox controller (pcrecomp's mapper): each input presses a key\r\n" \
    "stick_up = UPARROW\r\nstick_down = DOWNARROW\r\nstick_left = LEFTARROW\r\nstick_right = RIGHTARROW\r\n" \
    "dpad_up = UPARROW\r\ndpad_down = DOWNARROW\r\ndpad_left = LEFTARROW\r\ndpad_right = RIGHTARROW\r\n" \
    "rt = UPARROW      ; accelerate\r\nlt = DOWNARROW    ; brake, reverse\r\n" \
    "a = CTRL          ; fire\r\nb = ALT           ; hand-brake\r\nstart = ENTER\r\nback = ESCAPE\r\n"

present_hooks present_title = {
    .name = "Wacky Wheels",
    .section = "display",
    .frame = ww_frame,
    .key = dos32_key,
};

static DWORD WINAPI game_thread(LPVOID p) {
    (void)p;
    exit_code = dos32_run(&cfg);
    printf("[ww] WW.EXE exited (%ld)\n", exit_code);
    if (!headless) present_close();
    return 0;
}

int main(int argc, char** argv) {
    const char* game = "game";
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);   /* the presenter's lines, in order, in a redirected log */
    present_load_settings();             /* wackywheels.ini; the options below override it */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--headless")) headless = 1;
        else if (present_arg(argc, argv, &i)) {}   /* --scale, --fullscreen, --gdi... */
        else if (!strcmp(argv[i], "--log")) cfg.log = 1;
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) game = argv[++i];
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--shot") && i + 2 < argc && nshots < 16) {
            shots[nshots].at = atof(argv[++i]);
            GetFullPathNameA(argv[++i], MAX_PATH, shots[nshots++].what, NULL);
        } else if (!strcmp(argv[i], "--keys") && i + 1 < argc) nkeys = parse_due(argv[++i], keys, nkeys, 64);
        else {
            printf("usage: wackywheels [--game DIR] [--headless] [--seconds S] [--shot S FILE] [--keys \"S:key,...\"] [--log]\n"
                   "                   [--scale MODE] [--look natural|vivid] [--fullscreen] [--windowed] [--gdi] [--no-pad]\n");
            return 1;
        }
    }
    static char root[MAX_PATH];
    GetFullPathNameA(game, MAX_PATH, root, NULL);
    cfg.root = root;
    cfg.cwd = "\\";
    cfg.progname = "C:\\WW.EXE";
    cfg.args = "";
    cfg.image = recomp_image;
    cfg.image_base = recomp_image_base;
    cfg.image_size = recomp_image_size;
    cfg.entry = recomp_entry_va;
    cfg.stack = recomp_image_stack;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&qp0);
    dos32_on_retrace = on_retrace;
    printf("Wacky Wheels recomp: %s as C:\\\n", root);

    HANDLE t = CreateThread(NULL, 256u << 20, game_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (headless) { WaitForSingleObject(t, INFINITE); return (int)exit_code; }
    present_pad_keys(PAD_KEYS);
    present_run();                       /* until the window closes, or the game ends */
    dos32_quit = 1;
    WaitForSingleObject(t, 5000);
    return (int)exit_code;
}
