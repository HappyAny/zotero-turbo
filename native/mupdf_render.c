#include "mupdf_render.h"
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>

typedef SRWLOCK zot_mutex_t;
static SRWLOCK g_freetype_lock = SRWLOCK_INIT;
static SRWLOCK g_sysfont_lock = SRWLOCK_INIT;

static void zot_mutex_init(zot_mutex_t *m) { InitializeSRWLock(m); }
static void zot_mutex_destroy(zot_mutex_t *m) { (void)m; }
static void zot_mutex_lock(zot_mutex_t *m) { AcquireSRWLockExclusive(m); }
static void zot_mutex_unlock(zot_mutex_t *m) { ReleaseSRWLockExclusive(m); }
#else
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef pthread_mutex_t zot_mutex_t;
static pthread_mutex_t g_freetype_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_sysfont_lock = PTHREAD_MUTEX_INITIALIZER;

static void zot_mutex_init(zot_mutex_t *m) { pthread_mutex_init(m, NULL); }
static void zot_mutex_destroy(zot_mutex_t *m) { pthread_mutex_destroy(m); }
static void zot_mutex_lock(zot_mutex_t *m) { pthread_mutex_lock(m); }
static void zot_mutex_unlock(zot_mutex_t *m) { pthread_mutex_unlock(m); }
#endif

static void lock_cb(void *user, int lock) {
    if (lock == FZ_LOCK_FREETYPE) {
        zot_mutex_lock(&g_freetype_lock);
    } else {
        zot_mutex_lock(&((zot_mutex_t *)user)[lock]);
    }
}

static void unlock_cb(void *user, int lock) {
    if (lock == FZ_LOCK_FREETYPE) {
        zot_mutex_unlock(&g_freetype_lock);
    } else {
        zot_mutex_unlock(&((zot_mutex_t *)user)[lock]);
    }
}

static void silent_warning_cb(void *user, const char *message) {
    (void)user;
    (void)message;
}

static void copy_err(char *buf, int cap, const char *msg) {
    if (!buf || cap <= 0) return;
    if (!msg) msg = "unknown mupdf error";
    snprintf(buf, (size_t)cap, "%s", msg);
}

const char *zot_mupdf_version(void) {
    return FZ_VERSION;
}

/* ============================================================================
 * Cross-Platform Zero-Copy System Font Loader for MuPDF
 * Resolves non-embedded CJK (GB1/CNS1/Japan1/Korea1), Chinese UTF-8 & GBK
 * PostScript font names, Windows/Office/Math/Symbol fonts, and Unicode
 * fallbacks using OS shared read-only memory mappings (zero private RAM copy!)
 * plus Windows GDI exact-face lookup (GDI32.dll only) for user-installed fonts.
 * ============================================================================ */

#define ZOT_MAX_MAPPED_SYSFONTS 48

typedef struct {
    char path[384];
    const unsigned char *data;
    size_t len;
    int ok;
} MappedSysFont;

static MappedSysFont g_mapped_sysfonts[ZOT_MAX_MAPPED_SYSFONTS];
static int g_mapped_sysfont_count = 0;

#if defined(_WIN32)
static char g_win_fonts_dir[320] = {0};
static int g_win_fonts_dir_init = 0;

static const char *get_win_fonts_dir(void) {
    zot_mutex_lock(&g_sysfont_lock);
    if (!g_win_fonts_dir_init) {
        wchar_t wdir[MAX_PATH];
        UINT n = GetWindowsDirectoryW(wdir, MAX_PATH);
        if (n > 0 && n < MAX_PATH - 16) {
            char utf8[280];
            int len = WideCharToMultiByte(CP_UTF8, 0, wdir, -1, utf8, (int)sizeof(utf8), NULL, NULL);
            if (len > 0 && (size_t)len + 8 < sizeof(g_win_fonts_dir)) {
                size_t slen = strlen(utf8);
                if (slen > 0 && (utf8[slen - 1] == '\\' || utf8[slen - 1] == '/')) {
                    snprintf(g_win_fonts_dir, sizeof(g_win_fonts_dir), "%sFonts\\", utf8);
                } else {
                    snprintf(g_win_fonts_dir, sizeof(g_win_fonts_dir), "%s\\Fonts\\", utf8);
                }
            }
        }
        if (!g_win_fonts_dir[0]) {
            snprintf(g_win_fonts_dir, sizeof(g_win_fonts_dir), "C:\\Windows\\Fonts\\");
        }
        g_win_fonts_dir_init = 1;
    }
    zot_mutex_unlock(&g_sysfont_lock);
    return g_win_fonts_dir;
}
#endif

static int get_mapped_sysfont(const char *path, const unsigned char **out_data, size_t *out_len) {
    if (!path || !path[0]) return 0;

    zot_mutex_lock(&g_sysfont_lock);
    for (int i = 0; i < g_mapped_sysfont_count; i++) {
        if (strcmp(g_mapped_sysfonts[i].path, path) == 0) {
            int ok = g_mapped_sysfonts[i].ok;
            if (ok) {
                *out_data = g_mapped_sysfonts[i].data;
                *out_len = g_mapped_sysfonts[i].len;
            }
            zot_mutex_unlock(&g_sysfont_lock);
            return ok;
        }
    }
    zot_mutex_unlock(&g_sysfont_lock);

    const unsigned char *mapped = NULL;
    size_t mapped_len = 0;

#if defined(_WIN32)
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    if (wlen > 0 && wlen < 1024) {
        wchar_t wpath[1024];
        if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, wlen) > 0) {
            HANDLE hFile = CreateFileW(
                wpath,
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                NULL,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                NULL
            );
            if (hFile != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER sz;
                if (GetFileSizeEx(hFile, &sz) && sz.QuadPart > 64 && sz.QuadPart <= (128LL << 20)) {
                    HANDLE hMap = CreateFileMappingW(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
                    if (hMap) {
                        void *view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
                        if (view) {
                            mapped = (const unsigned char *)view;
                            mapped_len = (size_t)sz.QuadPart;
                        }
                        CloseHandle(hMap);
                    }
                }
                CloseHandle(hFile);
            }
        }
    }
#else
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > 64 && st.st_size <= (off_t)(128LL << 20)) {
            void *view = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
            if (view != MAP_FAILED) {
                mapped = (const unsigned char *)view;
                mapped_len = (size_t)st.st_size;
            }
        }
        close(fd);
    }
#endif

    zot_mutex_lock(&g_sysfont_lock);
    for (int i = 0; i < g_mapped_sysfont_count; i++) {
        if (strcmp(g_mapped_sysfonts[i].path, path) == 0) {
            // Another worker raced and populated this slot first: unmap our duplicate mapping cleanly.
            if (mapped) {
#if defined(_WIN32)
                UnmapViewOfFile(mapped);
#else
                munmap((void *)mapped, mapped_len);
#endif
            }
            int ok = g_mapped_sysfonts[i].ok;
            if (ok) {
                *out_data = g_mapped_sysfonts[i].data;
                *out_len = g_mapped_sysfonts[i].len;
            }
            zot_mutex_unlock(&g_sysfont_lock);
            return ok;
        }
    }
    if (g_mapped_sysfont_count < ZOT_MAX_MAPPED_SYSFONTS) {
        MappedSysFont *slot = &g_mapped_sysfonts[g_mapped_sysfont_count++];
        snprintf(slot->path, sizeof(slot->path), "%s", path);
        slot->data = mapped;
        slot->len = mapped_len;
        slot->ok = mapped != NULL ? 1 : 0;
        if (slot->ok) {
            *out_data = slot->data;
            *out_len = slot->len;
        }
        zot_mutex_unlock(&g_sysfont_lock);
        return slot->ok;
    }
    zot_mutex_unlock(&g_sysfont_lock);

    // Cache full: release mapping (never leak) and fail over to next candidate or buffer load.
    if (mapped) {
#if defined(_WIN32)
        UnmapViewOfFile(mapped);
#else
        munmap((void *)mapped, mapped_len);
#endif
    }
    return 0;
}

static fz_font *load_mapped_font_file(fz_context *ctx, const char *display_name, const char *full_path, int index) {
    const unsigned char *data = NULL;
    size_t len = 0;
    if (!get_mapped_sysfont(full_path, &data, &len) || !data || len == 0 || len > (size_t)INT_MAX) {
        return NULL;
    }
    fz_font *font = NULL;
    fz_var(font);
    fz_try(ctx) {
        font = fz_new_font_from_memory(ctx, display_name, data, (int)len, index, 0);
    }
    fz_catch(ctx) {
        font = NULL;
    }
    return font;
}

#if defined(_WIN32)
static fz_font *load_win_font(fz_context *ctx, const char *display_name, const char *filename, int index) {
    char full[384];
    int n = snprintf(full, sizeof(full), "%s%s", get_win_fonts_dir(), filename);
    if (n <= 0 || (size_t)n >= sizeof(full)) return NULL;
    return load_mapped_font_file(ctx, display_name, full, index);
}
#endif

static const char *strip_subset_prefix(const char *name) {
    if (!name) return "";
    // Standard PDF font subset tag: 6 uppercase ASCII letters followed by '+' (e.g. ABCDEF+SimSun)
    int i;
    for (i = 0; i < 6; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 'A' || c > 'Z') return name;
    }
    return name[6] == '+' ? name + 7 : name;
}

static int contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static int contains_bytes(const char *hay, const char *needle) {
    return (hay && needle && needle[0] && strstr(hay, needle) != NULL) ? 1 : 0;
}

static int is_pdf_base14_name(const char *name) {
    static const char *const kBase14[] = {
        "Courier", "Courier-Bold", "Courier-Oblique", "Courier-BoldOblique",
        "Helvetica", "Helvetica-Bold", "Helvetica-Oblique", "Helvetica-BoldOblique",
        "Times-Roman", "Times-Bold", "Times-Italic", "Times-BoldItalic",
        "Symbol", "ZapfDingbats",
        NULL
    };
    if (!name || !name[0]) return 0;
    for (int i = 0; kBase14[i]; i++) {
        if (strcmp(name, kBase14[i]) == 0) return 1;
    }
    return 0;
}

static int name_hints_bold(const char *name) {
    return contains_ci(name, "bold") || contains_ci(name, "heavy") ||
           contains_ci(name, "black") || contains_ci(name, "demi") ||
           contains_ci(name, "-b") || contains_ci(name, ",b") ||
           contains_bytes(name, "\xE7\xB2\x97") || /* UTF-8 粗 */
           contains_bytes(name, "\xB4\xD6");       /* GBK 粗 */
}

/* Detect UTF-8 CJK Unified/Kana/Hangul (3-byte E3..ED/EF sequences) or raw GBK Chinese byte pairs
 * without misclassifying European Latin-1 UTF-8 accented font names (C2..C5 xx). */
static int name_looks_cjk(const char *name) {
    if (!name || !name[0]) return 0;
    if (contains_ci(name, "--gb1") || contains_ci(name, "-gb1") ||
        contains_ci(name, "_gb2312") || contains_ci(name, "gb2312") ||
        contains_ci(name, "gbk") || contains_ci(name, "gb18030") ||
        contains_ci(name, "cjk") || contains_ci(name, "--cns1") ||
        contains_ci(name, "--japan1") || contains_ci(name, "--korea1") ||
        contains_ci(name, "big5") || contains_ci(name, "cidfont+") ||
        contains_ci(name, "arialunicode") || contains_ci(name, "arial unicode") ||
        strncmp(name, "C2_", 3) == 0 || strncmp(name, "C0_", 3) == 0 ||
        strncmp(name, "g_d0_f", 6) == 0) {
        return 1;
    }
    // Generic non-embedded TrueType / CAJ / Founder generator names (TT0..TT9, E-BZ/E-HZ/E-HT/E-KT/E-FS)
    if (name[0] == 'T' && name[1] == 'T' && isdigit((unsigned char)name[2])) {
        return 1;
    }
    if (name[0] == 'E' && name[1] == '-' && isalpha((unsigned char)name[2]) && name[3] != '\0') {
        return 1;
    }
    // Common Chinese foundry prefixes (FangZheng FZ*, HanYi HY*)
    if (((name[0] == 'F' && name[1] == 'Z') || (name[0] == 'H' && name[1] == 'Y')) &&
        isalpha((unsigned char)name[2])) {
        return 1;
    }
    const unsigned char *p = (const unsigned char *)name;
    while (*p) {
        // UTF-8 CJK/Kana/Hangul/Fullwidth: U+3000..U+D7FF (E3..ED) or U+F900..U+FFEF (EF)
        if (((p[0] >= 0xE3 && p[0] <= 0xED) || p[0] == 0xEF) &&
            (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
            return 1;
        }
        // Raw GBK/GB2312 2-byte Chinese character (lead 0xB0..0xF7, trail 0xA1..0xFE, not valid 2-byte UTF-8)
        if (p[0] >= 0xB0 && p[0] <= 0xF7 && p[1] >= 0xA1 && p[1] <= 0xFE) {
            if (!((p[0] >= 0xC2 && p[0] <= 0xDF) && (p[1] >= 0x80 && p[1] <= 0xBF))) {
                return 1;
            }
        }
        p++;
    }
    return 0;
}

typedef struct {
    const char *file;
    int index;
} FontCandidate;

static fz_font *load_first_candidate(fz_context *ctx, const char *display_name, const FontCandidate *list) {
    if (!list) return NULL;
    for (int i = 0; list[i].file; i++) {
#if defined(_WIN32)
        fz_font *f = load_win_font(ctx, display_name, list[i].file, list[i].index);
#else
        fz_font *f = load_mapped_font_file(ctx, display_name, list[i].file, list[i].index);
#endif
        if (f) return f;
    }
    return NULL;
}

#if defined(_WIN32)
static int wface_eq_norm(const wchar_t *a, const wchar_t *b) {
    if (!a || !b) return 0;
    size_t ia = 0, ib = 0;
    while (a[ia] || b[ib]) {
        while (a[ia] == L' ' || a[ia] == L'-' || a[ia] == L'_' || a[ia] == L',') ia++;
        while (b[ib] == L' ' || b[ib] == L'-' || b[ib] == L'_' || b[ib] == L',') ib++;
        wchar_t ca = a[ia];
        wchar_t cb = b[ib];
        if (!ca && !cb) return 1;
        if (!ca || !cb) return 0;
        if (ca >= L'A' && ca <= L'Z') ca = (wchar_t)(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = (wchar_t)(cb - L'A' + L'a');
        if (ca != cb) return 0;
        ia++;
        ib++;
    }
    return 1;
}

static void strip_ps_style_suffix(char *buf) {
    static const char *const kSuffixes[] = {
        ",BoldItalic", ",BoldOblique", ",Bold", ",Italic", ",Oblique", ",Regular",
        "-BoldItalic", "-BoldOblique", "-BoldMT", "-ItalicMT", "-BoldItalicMT",
        "-Identity-H", "-Identity-V", "-UniGB-UTF16-H", "-UniGB-UCS2-H",
        "-Regular", "-Roman", "-Medium", "-Light", "-Bold", "-Italic", "-Oblique",
        "PS-BoldItalicMT", "PS-BoldMT", "PS-ItalicMT", "PSMT", "MT",
        NULL
    };
    int changed = 1;
    while (changed) {
        changed = 0;
        size_t len = strlen(buf);
        for (int i = 0; kSuffixes[i]; i++) {
            size_t slen = strlen(kSuffixes[i]);
            if (len > slen) {
                const char *tail = buf + len - slen;
                size_t j = 0;
                while (j < slen && tolower((unsigned char)tail[j]) == tolower((unsigned char)kSuffixes[i][j])) j++;
                if (j == slen) {
                    buf[len - slen] = '\0';
                    changed = 1;
                    break;
                }
            }
        }
    }
}

static fz_font *try_load_gdi_font(fz_context *ctx, const char *orig_name, const char *clean_name, int bold, int italic) {
    if (!clean_name || !clean_name[0]) return NULL;
    char fam[128];
    snprintf(fam, sizeof(fam), "%s", clean_name);
    strip_ps_style_suffix(fam);
    if (!fam[0]) return NULL;

    wchar_t wface[128];
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, fam, -1, wface, 128);
    if (wn <= 0) {
        // Many Chinese PDFs encode font names in raw GBK (CP936) instead of UTF-8!
        wn = MultiByteToWideChar(936, 0, fam, -1, wface, 128);
    }
    if (wn <= 0) {
        wn = MultiByteToWideChar(CP_ACP, 0, fam, -1, wface, 128);
    }
    if (wn <= 0 || wface[0] == 0) return NULL;

    // Use CreateCompatibleDC(NULL) (GDI32.dll ONLY — zero USER32.dll dependency!)
    HDC hdc = CreateCompatibleDC(NULL);
    if (!hdc) return NULL;

    HFONT hfont = CreateFontW(
        0, 0, 0, 0,
        bold ? FW_BOLD : FW_NORMAL,
        italic ? TRUE : FALSE,
        FALSE, FALSE,
        DEFAULT_CHARSET,
        OUT_TT_ONLY_PRECIS,
        CLIP_DEFAULT_PRECIS,
        DEFAULT_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE,
        wface
    );
    if (!hfont) {
        DeleteDC(hdc);
        return NULL;
    }

    HGDIOBJ old_obj = SelectObject(hdc, hfont);
    wchar_t actual_face[128] = {0};
    int flen = GetTextFaceW(hdc, 128, actual_face);
    if (flen <= 0 || !wface_eq_norm(wface, actual_face)) {
        SelectObject(hdc, old_obj);
        DeleteObject(hfont);
        DeleteDC(hdc);
        return NULL;
    }

    // Check TTC ('ttcf' little-endian tag) first so TrueType Collections keep valid table offsets
    DWORD table_tag = 0x66637474u; /* 't' | ('t'<<8) | ('c'<<16) | ('f'<<24) */
    DWORD data_len = GetFontData(hdc, table_tag, 0, NULL, 0);
    int is_ttc = 1;
    if (data_len == GDI_ERROR || data_len <= 64 || data_len > (64u << 20)) {
        table_tag = 0;
        is_ttc = 0;
        data_len = GetFontData(hdc, 0, 0, NULL, 0);
    }

    unsigned char *raw = NULL;
    if (data_len != GDI_ERROR && data_len > 64 && data_len <= (64u << 20)) {
        raw = (unsigned char *)malloc(data_len);
        if (raw) {
            DWORD got = GetFontData(hdc, table_tag, 0, raw, data_len);
            if (got != data_len) {
                free(raw);
                raw = NULL;
            }
        }
    }

    SelectObject(hdc, old_obj);
    DeleteObject(hfont);
    DeleteDC(hdc);

    if (!raw) return NULL;

    unsigned ttc_num_fonts = 0;
    if (is_ttc && data_len >= 12) {
        ttc_num_fonts = ((unsigned)raw[8] << 24) |
                        ((unsigned)raw[9] << 16) |
                        ((unsigned)raw[10] << 8) |
                        (unsigned)raw[11];
    }

    fz_buffer *buf = NULL;
    fz_font *font = NULL;
    fz_var(buf);
    fz_var(font);
    fz_try(ctx) {
        buf = fz_new_buffer(ctx, (size_t)data_len);
        fz_append_data(ctx, buf, raw, (size_t)data_len);
        free(raw);
        raw = NULL;

        int sub_idx = 0;
        if (is_ttc && ttc_num_fonts > 1 && ttc_num_fonts <= 8) {
            // If TTC has multiple faces (e.g. SimSun/NSimSun or Cambria/Cambria Math), match by face name if needed
            char actual_utf8[128] = {0};
            WideCharToMultiByte(CP_UTF8, 0, actual_face, -1, actual_utf8, (int)sizeof(actual_utf8), NULL, NULL);
            for (unsigned idx = 0; idx < ttc_num_fonts; idx++) {
                fz_font *cand = fz_new_font_from_buffer(ctx, NULL, buf, (int)idx, 0);
                const char *cname = fz_font_name(ctx, cand);
                if (cname && actual_utf8[0] && contains_ci(cname, actual_utf8)) {
                    sub_idx = (int)idx;
                    fz_drop_font(ctx, cand);
                    break;
                }
                fz_drop_font(ctx, cand);
            }
        }
        font = fz_new_font_from_buffer(ctx, orig_name, buf, sub_idx, 0);
    }
    fz_always(ctx) {
        if (raw) free(raw);
        fz_drop_buffer(ctx, buf);
    }
    fz_catch(ctx) {
        font = NULL;
    }
    return font;
}
#endif

static fz_font *try_load_named_cjk_font(fz_context *ctx, const char *orig_name, const char *name, int bold) {
    if (!name || !name[0]) return NULL;
    int is_bold = bold || name_hints_bold(name);

#if defined(_WIN32)
    static const FontCandidate kSTZhongsong[] = { {"STZHONGS.TTF", 0}, {"STSONG.TTF", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kSTSong[]      = { {"STSONG.TTF", 0}, {"simsun.ttc", 0}, {"msyh.ttc", 0}, {NULL, 0} };
    static const FontCandidate kSTFangsong[]  = { {"STFANGSO.TTF", 0}, {"simfang.ttf", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kSTKaiti[]     = { {"STKAITI.TTF", 0}, {"simkai.ttf", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kSTXihei[]     = { {"STXIHEI.TTF", 0}, {"simhei.ttf", 0}, {"msyh.ttc", 0}, {NULL, 0} };
    static const FontCandidate kSTXingkai[]   = { {"STXINGKA.TTF", 0}, {"simkai.ttf", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kSTLiti[]      = { {"STLITI.TTF", 0}, {"SIMLI.TTF", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kSTXinwei[]    = { {"STXINWEI.TTF", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kFangSong[]    = { {"simfang.ttf", 0}, {"STFANGSO.TTF", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kKaiTi[]       = { {"simkai.ttf", 0}, {"STKAITI.TTF", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kYaHei[]       = { {"msyh.ttc", 0}, {"simhei.ttf", 0}, {"Deng.ttf", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kYaHeiBold[]   = { {"msyhbd.ttc", 0}, {"msyh.ttc", 0}, {"simhei.ttf", 0}, {NULL, 0} };
    static const FontCandidate kDengXian[]    = { {"Deng.ttf", 0}, {"msyh.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kDengXianBold[]= { {"Dengb.ttf", 0}, {"Deng.ttf", 0}, {"msyhbd.ttc", 0}, {NULL, 0} };
    static const FontCandidate kLiSu[]        = { {"SIMLI.TTF", 0}, {"STLITI.TTF", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kYouYuan[]     = { {"SIMYOU.TTF", 0}, {"msyh.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kSimHei[]      = { {"simhei.ttf", 0}, {"msyh.ttc", 0}, {"STXIHEI.TTF", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kNSimSun[]     = { {"simsun.ttc", 1}, {"simsun.ttc", 0}, {"STSONG.TTF", 0}, {NULL, 0} };
    static const FontCandidate kSimSun[]      = { {"simsun.ttc", 0}, {"STSONG.TTF", 0}, {"simfang.ttf", 0}, {"msyh.ttc", 0}, {NULL, 0} };
    static const FontCandidate kJhengHei[]    = { {"msjh.ttc", 0}, {"mingliu.ttc", 0}, {"msyh.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kJhengHeiBold[]= { {"msjhbd.ttc", 0}, {"msjh.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kMingLiU[]     = { {"mingliu.ttc", 0}, {"msjh.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kJpMincho[]    = { {"yumin.ttf", 0}, {"msmincho.ttc", 0}, {"YuGothR.ttc", 0}, {"msgothic.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kJpGothic[]    = { {"YuGothR.ttc", 0}, {"msgothic.ttc", 0}, {"meiryo.ttc", 0}, {"msyh.ttc", 0}, {NULL, 0} };
    static const FontCandidate kJpGothicBold[]= { {"YuGothB.ttc", 0}, {"YuGothM.ttc", 0}, {"YuGothR.ttc", 0}, {"msgothic.ttc", 0}, {NULL, 0} };
    static const FontCandidate kKrMalgun[]    = { {"malgun.ttf", 0}, {"batang.ttc", 0}, {"gulim.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kKrMalgunBold[]= { {"malgunbd.ttf", 0}, {"malgun.ttf", 0}, {"simsun.ttc", 0}, {NULL, 0} };

    // Sinotype (华文)
    if (contains_ci(name, "stzhongsong") || contains_bytes(name, "\xE5\x8D\x8E\xE6\x96\x87\xE4\xB8\xAD\xE5\xAE\x8B") || contains_bytes(name, "\xBB\xAA\xCE\xC4\xD6\xD0\xCB\xCE"))
        return load_first_candidate(ctx, orig_name, kSTZhongsong);
    if (contains_ci(name, "stfangsong") || contains_bytes(name, "\xE5\x8D\x8E\xE6\x96\x87\xE4\xBB\xBF\xE5\xAE\x8B") || contains_bytes(name, "\xBB\xAA\xCE\xC4\xB7\xC2\xCB\xCE"))
        return load_first_candidate(ctx, orig_name, kSTFangsong);
    if (contains_ci(name, "stkaiti") || contains_bytes(name, "\xE5\x8D\x8E\xE6\x96\x87\xE6\xA5\xB7\xE4\xBD\x93") || contains_bytes(name, "\xBB\xAA\xCE\xC4\xBF\xAC\xCC\xE5"))
        return load_first_candidate(ctx, orig_name, kSTKaiti);
    if (contains_ci(name, "stxihei") || contains_ci(name, "stheiti") || contains_bytes(name, "\xE5\x8D\x8E\xE6\x96\x87\xE7\xBB\x86\xE9\xBB\x91") || contains_bytes(name, "\xBB\xAA\xCE\xC4\xCF\xB8\xBA\xDA"))
        return load_first_candidate(ctx, orig_name, kSTXihei);
    if (contains_ci(name, "stxingkai") || contains_bytes(name, "\xE5\x8D\x8E\xE6\x96\x87\xE8\xA1\x8C\xE6\xA5\xB7") || contains_bytes(name, "\xBB\xAA\xCE\xC4\xD0\xD0\xBF\xAC"))
        return load_first_candidate(ctx, orig_name, kSTXingkai);
    if (contains_ci(name, "stliti") || contains_bytes(name, "\xE5\x8D\x8E\xE6\x96\x87\xE9\x9A\xB6\xE4\xB9\xA6") || contains_bytes(name, "\xBB\xAA\xCE\xC4\xC1\xA5\xCA\xE9"))
        return load_first_candidate(ctx, orig_name, kSTLiti);
    if (contains_ci(name, "stxinwei") || contains_bytes(name, "\xE5\x8D\x8E\xE6\x96\x87\xE6\x96\xB0\xE9\xAD\x8F") || contains_bytes(name, "\xBB\xAA\xCE\xC4\xD0\xC2\xCE\xBA"))
        return load_first_candidate(ctx, orig_name, kSTXinwei);
    if (contains_ci(name, "stsong") || contains_bytes(name, "\xE5\x8D\x8E\xE6\x96\x87\xE5\xAE\x8B\xE4\xBD\x93") || contains_bytes(name, "\xBB\xAA\xCE\xC4\xCB\xCE\xCC\xE5"))
        return load_first_candidate(ctx, orig_name, kSTSong);

    // FangSong / KaiTi / YaHei / DengXian / LiSu / YouYuan / SimHei / SimSun (ASCII + UTF-8 + GBK + FangZheng + Adobe)
    if (contains_ci(name, "fangsong") || contains_ci(name, "fzfs") || contains_bytes(name, "\xE4\xBB\xBF\xE5\xAE\x8B") || contains_bytes(name, "\xB7\xC2\xCB\xCE"))
        return load_first_candidate(ctx, orig_name, kFangSong);
    if (contains_ci(name, "kaiti") || contains_ci(name, "fzkai") || contains_ci(name, "fzkt") || contains_ci(name, "biaukai") || contains_ci(name, "dfkai") || contains_bytes(name, "\xE6\xA5\xB7\xE4\xBD\x93") || contains_bytes(name, "\xBF\xAC\xCC\xE5"))
        return load_first_candidate(ctx, orig_name, kKaiTi);
    if (contains_ci(name, "yahei") || contains_ci(name, "msyh") || contains_bytes(name, "\xE9\x9B\x85\xE9\xBB\x91") || contains_bytes(name, "\xD1\xC5\xBA\xDA"))
        return load_first_candidate(ctx, orig_name, is_bold ? kYaHeiBold : kYaHei);
    if (contains_ci(name, "dengxian") || contains_bytes(name, "\xE7\xAD\x89\xE7\xBA\xBF") || contains_bytes(name, "\xB5\xC8\xCF\xDF"))
        return load_first_candidate(ctx, orig_name, is_bold ? kDengXianBold : kDengXian);
    if (contains_ci(name, "lisu") || contains_bytes(name, "\xE9\x9A\xB6\xE4\xB9\xA6") || contains_bytes(name, "\xC1\xA5\xCA\xE9"))
        return load_first_candidate(ctx, orig_name, kLiSu);
    if (contains_ci(name, "youyuan") || contains_bytes(name, "\xE5\xB9\xBC\xE5\x9C\x86") || contains_bytes(name, "\xD3\xD7\xD4\xB2"))
        return load_first_candidate(ctx, orig_name, kYouYuan);
    if (contains_ci(name, "simhei") || contains_ci(name, "heiti") || contains_ci(name, "fzht") || contains_ci(name, "fzhei") || contains_ci(name, "pingfang") || contains_ci(name, "sourcehansans") || contains_ci(name, "notosanscjk") || contains_bytes(name, "\xE9\xBB\x91\xE4\xBD\x93") || contains_bytes(name, "\xBA\xDA\xCC\xE5"))
        return load_first_candidate(ctx, orig_name, kSimHei);
    if (contains_ci(name, "nsimsun") || contains_bytes(name, "\xE6\x96\xB0\xE5\xAE\x8B\xE4\xBD\x93") || contains_bytes(name, "\xD0\xC2\xCB\xCE\xCC\xE5"))
        return load_first_candidate(ctx, orig_name, kNSimSun);
    if (contains_ci(name, "simsun") || contains_ci(name, "songti") || contains_ci(name, "adobesong") || contains_ci(name, "fzshusong") || contains_ci(name, "fzss") || contains_ci(name, "fzbys") || contains_ci(name, "fzxbs") || contains_ci(name, "sourcehanserif") || contains_ci(name, "notoserifcjk") || contains_bytes(name, "\xE5\xAE\x8B\xE4\xBD\x93") || contains_bytes(name, "\xE4\xB9\xA6\xE5\xAE\x8B") || contains_bytes(name, "\xCB\xCE\xCC\xE5") || contains_bytes(name, "\xCA\xE9\xCB\xCE"))
        return load_first_candidate(ctx, orig_name, kSimSun);

    // Traditional Chinese / Japanese / Korean named fonts
    if (contains_ci(name, "jhenghei") || contains_ci(name, "msjh") || contains_bytes(name, "\xE6\xAD\xA3\xE9\xBB\x91"))
        return load_first_candidate(ctx, orig_name, is_bold ? kJhengHeiBold : kJhengHei);
    if (contains_ci(name, "mingliu") || contains_ci(name, "adobeming") || contains_ci(name, "msung") || contains_bytes(name, "\xE6\x98\x8E\xE9\xAB\x94") || contains_bytes(name, "\xE7\xB4\xB0\xE6\x98\x8E"))
        return load_first_candidate(ctx, orig_name, kMingLiU);
    if (contains_ci(name, "mincho") || contains_ci(name, "kozmin") || contains_ci(name, "heiseimin") || contains_ci(name, "ryumin"))
        return load_first_candidate(ctx, orig_name, kJpMincho);
    if (contains_ci(name, "yugoth") || contains_ci(name, "msgothic") || contains_ci(name, "ms-gothic") || contains_ci(name, "ms-pgothic") || contains_ci(name, "meiryo") || contains_ci(name, "kozgo") || contains_ci(name, "heiseikakugo") || contains_ci(name, "hiragino"))
        return load_first_candidate(ctx, orig_name, is_bold ? kJpGothicBold : kJpGothic);
    if (contains_ci(name, "malgun") || contains_ci(name, "batang") || contains_ci(name, "gulim") || contains_ci(name, "dotum") || contains_ci(name, "myungjo") || contains_ci(name, "hygothic") || contains_ci(name, "hysmyeongjo"))
        return load_first_candidate(ctx, orig_name, is_bold ? kKrMalgunBold : kKrMalgun);
#elif defined(__APPLE__)
    static const FontCandidate kMacSerif[] = {
        {"/System/Library/Fonts/Supplemental/Songti.ttc", 0},
        {"/Library/Fonts/Songti.ttc", 0},
        {"/System/Library/Fonts/STHeiti Light.ttc", 0},
        {"/System/Library/Fonts/PingFang.ttc", 0},
        {NULL, 0}
    };
    static const FontCandidate kMacSans[] = {
        {"/System/Library/Fonts/PingFang.ttc", 0},
        {"/System/Library/Fonts/Hiragino Sans GB.ttc", 0},
        {"/System/Library/Fonts/STHeiti Medium.ttc", 0},
        {"/System/Library/Fonts/STHeiti Light.ttc", 0},
        {NULL, 0}
    };
    static const FontCandidate kMacKai[] = {
        {"/System/Library/Fonts/Supplemental/Kaiti.ttc", 0},
        {"/System/Library/Fonts/Supplemental/Songti.ttc", 0},
        {"/System/Library/Fonts/PingFang.ttc", 0},
        {NULL, 0}
    };
    static const FontCandidate kMacKr[] = {
        {"/System/Library/Fonts/AppleSDGothicNeo.ttc", 0},
        {"/System/Library/Fonts/PingFang.ttc", 0},
        {NULL, 0}
    };
    if (contains_ci(name, "kaiti") || contains_ci(name, "fzkt") || contains_bytes(name, "\xE6\xA5\xB7\xE4\xBD\x93") || contains_bytes(name, "\xBF\xAC\xCC\xE5"))
        return load_first_candidate(ctx, orig_name, kMacKai);
    if (contains_ci(name, "simsun") || contains_ci(name, "song") || contains_ci(name, "fangsong") || contains_ci(name, "mingliu") || contains_ci(name, "mincho") || contains_ci(name, "fzss") || contains_ci(name, "fzfs") || contains_bytes(name, "\xE5\xAE\x8B") || contains_bytes(name, "\xCB\xCE"))
        return load_first_candidate(ctx, orig_name, kMacSerif);
    if (contains_ci(name, "simhei") || contains_ci(name, "heiti") || contains_ci(name, "yahei") || contains_ci(name, "dengxian") || contains_ci(name, "jhenghei") || contains_ci(name, "gothic") || contains_ci(name, "pingfang") || contains_ci(name, "fzht") || contains_bytes(name, "\xE9\xBB\x91") || contains_bytes(name, "\xBA\xDA"))
        return load_first_candidate(ctx, orig_name, kMacSans);
    if (contains_ci(name, "malgun") || contains_ci(name, "batang") || contains_ci(name, "gulim") || contains_ci(name, "dotum") || contains_ci(name, "myungjo"))
        return load_first_candidate(ctx, orig_name, kMacKr);
    (void)is_bold;
#else
    static const FontCandidate kLinSerif[] = {
        {"/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc", 0},
        {"/usr/share/fonts/noto-cjk/NotoSerifCJK-Regular.ttc", 0},
        {"/usr/share/fonts/truetype/arphic/uming.ttc", 0},
        {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 0},
        {"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", 0},
        {"/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc", 0},
        {"/usr/share/fonts/truetype/wqy/wqy-microhei.ttc", 0},
        {NULL, 0}
    };
    static const FontCandidate kLinSans[] = {
        {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 0},
        {"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", 0},
        {"/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc", 0},
        {"/usr/share/fonts/truetype/wqy/wqy-microhei.ttc", 0},
        {"/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc", 0},
        {NULL, 0}
    };
    if (contains_ci(name, "simsun") || contains_ci(name, "song") || contains_ci(name, "fangsong") || contains_ci(name, "kaiti") || contains_ci(name, "mingliu") || contains_ci(name, "mincho") || contains_ci(name, "fzss") || contains_ci(name, "fzfs") || contains_ci(name, "fzkt") || contains_bytes(name, "\xE5\xAE\x8B") || contains_bytes(name, "\xE6\xA5\xB7") || contains_bytes(name, "\xCB\xCE") || contains_bytes(name, "\xBF\xAC"))
        return load_first_candidate(ctx, orig_name, kLinSerif);
    if (contains_ci(name, "simhei") || contains_ci(name, "heiti") || contains_ci(name, "yahei") || contains_ci(name, "dengxian") || contains_ci(name, "jhenghei") || contains_ci(name, "gothic") || contains_ci(name, "malgun") || contains_ci(name, "batang") || contains_ci(name, "gulim") || contains_ci(name, "fzht") || contains_bytes(name, "\xE9\xBB\x91") || contains_bytes(name, "\xBA\xDA"))
        return load_first_candidate(ctx, orig_name, kLinSans);
    (void)is_bold;
#endif
    return NULL;
}

static fz_font *try_load_cjk_by_ordering(fz_context *ctx, const char *display_name, int ordering, int serif, int bold) {
#if defined(_WIN32)
    static const FontCandidate kGBSerif[]     = { {"simsun.ttc", 0}, {"STSONG.TTF", 0}, {"simfang.ttf", 0}, {"msyh.ttc", 0}, {NULL, 0} };
    static const FontCandidate kGBSans[]      = { {"msyh.ttc", 0}, {"simhei.ttf", 0}, {"Deng.ttf", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kGBSansBold[]  = { {"msyhbd.ttc", 0}, {"simhei.ttf", 0}, {"msyh.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kCNSSerif[]    = { {"mingliu.ttc", 0}, {"simsun.ttc", 0}, {"msjh.ttc", 0}, {"msyh.ttc", 0}, {NULL, 0} };
    static const FontCandidate kCNSSans[]     = { {"msjh.ttc", 0}, {"mingliu.ttc", 0}, {"msyh.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kCNSSansBold[] = { {"msjhbd.ttc", 0}, {"msjh.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kJPSerif[]     = { {"yumin.ttf", 0}, {"msmincho.ttc", 0}, {"YuGothR.ttc", 0}, {"msgothic.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kJPSans[]      = { {"YuGothR.ttc", 0}, {"msgothic.ttc", 0}, {"meiryo.ttc", 0}, {"msyh.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kJPSansBold[]  = { {"YuGothB.ttc", 0}, {"YuGothM.ttc", 0}, {"YuGothR.ttc", 0}, {"msgothic.ttc", 0}, {NULL, 0} };
    static const FontCandidate kKRSans[]      = { {"malgun.ttf", 0}, {"batang.ttc", 0}, {"gulim.ttc", 0}, {"simsun.ttc", 0}, {NULL, 0} };
    static const FontCandidate kKRSansBold[]  = { {"malgunbd.ttf", 0}, {"malgun.ttf", 0}, {"simsun.ttc", 0}, {NULL, 0} };

    switch (ordering) {
        case FZ_ADOBE_CNS:
            return load_first_candidate(ctx, display_name, serif ? kCNSSerif : (bold ? kCNSSansBold : kCNSSans));
        case FZ_ADOBE_JAPAN:
            return load_first_candidate(ctx, display_name, serif ? kJPSerif : (bold ? kJPSansBold : kJPSans));
        case FZ_ADOBE_KOREA:
            return load_first_candidate(ctx, display_name, bold ? kKRSansBold : kKRSans);
        case FZ_ADOBE_GB:
        default:
            return load_first_candidate(ctx, display_name, serif ? kGBSerif : (bold ? kGBSansBold : kGBSans));
    }
#elif defined(__APPLE__)
    static const FontCandidate kMacSerif[] = {
        {"/System/Library/Fonts/Supplemental/Songti.ttc", 0},
        {"/Library/Fonts/Songti.ttc", 0},
        {"/System/Library/Fonts/STHeiti Light.ttc", 0},
        {"/System/Library/Fonts/PingFang.ttc", 0},
        {NULL, 0}
    };
    static const FontCandidate kMacSans[] = {
        {"/System/Library/Fonts/PingFang.ttc", 0},
        {"/System/Library/Fonts/Hiragino Sans GB.ttc", 0},
        {"/System/Library/Fonts/STHeiti Medium.ttc", 0},
        {"/System/Library/Fonts/STHeiti Light.ttc", 0},
        {NULL, 0}
    };
    static const FontCandidate kMacKr[] = {
        {"/System/Library/Fonts/AppleSDGothicNeo.ttc", 0},
        {"/System/Library/Fonts/PingFang.ttc", 0},
        {NULL, 0}
    };
    (void)bold;
    if (ordering == FZ_ADOBE_KOREA) return load_first_candidate(ctx, display_name, kMacKr);
    return load_first_candidate(ctx, display_name, serif ? kMacSerif : kMacSans);
#else
    static const FontCandidate kLinSerif[] = {
        {"/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc", 0},
        {"/usr/share/fonts/noto-cjk/NotoSerifCJK-Regular.ttc", 0},
        {"/usr/share/fonts/truetype/arphic/uming.ttc", 0},
        {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 0},
        {"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", 0},
        {"/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc", 0},
        {"/usr/share/fonts/truetype/wqy/wqy-microhei.ttc", 0},
        {NULL, 0}
    };
    static const FontCandidate kLinSans[] = {
        {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 0},
        {"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", 0},
        {"/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc", 0},
        {"/usr/share/fonts/truetype/wqy/wqy-microhei.ttc", 0},
        {"/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc", 0},
        {NULL, 0}
    };
    (void)ordering;
    (void)bold;
    return load_first_candidate(ctx, display_name, serif ? kLinSerif : kLinSans);
#endif
}

static fz_font *zot_load_system_cjk_font(fz_context *ctx, const char *name, int ordering, int serif) {
    const char *clean = strip_subset_prefix(name);
    int is_bold = name_hints_bold(clean);

    // 1. Try exact/aliased CJK family match first (SimSun, SimHei, KaiTi, FangSong, YaHei, STSong, FZ*, GBK names, etc.)
    fz_font *font = try_load_named_cjk_font(ctx, name, clean, is_bold);
    if (font) return font;

#if defined(_WIN32)
    // 2. Try Windows GDI exact face lookup for any user-installed CJK font (e.g. FangZheng, Source Han, PingFang)
    if (clean[0]) {
        font = try_load_gdi_font(ctx, name, clean, is_bold, 0);
        if (font) return font;
    }
#endif

    // 3. Fall back to best matching system font for the CID ordering & serif style
    return try_load_cjk_by_ordering(ctx, name, ordering, serif, is_bold);
}

static fz_font *zot_load_system_font(fz_context *ctx, const char *name, int bold, int italic, int needs_exact_metrics) {
    if (!name || !name[0]) return NULL;
    const char *clean = strip_subset_prefix(name);
    if (!clean[0]) return NULL;

    // Keep MuPDF's built-in exact-metric URW Base14 CFF fonts for standard PDF Base14 PostScript names
    if (is_pdf_base14_name(clean)) {
        return NULL;
    }

    // 1. Match non-CID CJK font names (very common in Chinese Word/WPS/Acrobat/CAJ PDFs!)
    fz_font *cjk = try_load_named_cjk_font(ctx, name, clean, bold);
    if (cjk) return cjk;

#if defined(_WIN32)
    // 2. Fast zero-copy mapped lookup for common Windows Office / Academic / Math / Symbol fonts
    if (contains_ci(clean, "cambriamath") || contains_ci(clean, "cambria math")) {
        fz_font *f = load_win_font(ctx, name, "cambria.ttc", 1);
        if (f) return f;
    } else if (contains_ci(clean, "cambria")) {
        const char *fn = (bold && italic) ? "cambriaz.ttf" : (bold ? "cambriab.ttf" : (italic ? "cambriai.ttf" : "cambria.ttc"));
        fz_font *f = load_win_font(ctx, name, fn, 0);
        if (f) return f;
    } else if (contains_ci(clean, "calibri")) {
        const char *fn = (bold && italic) ? "calibriz.ttf" : (bold ? "calibrib.ttf" : (italic ? "calibrii.ttf" : "calibri.ttf"));
        fz_font *f = load_win_font(ctx, name, fn, 0);
        if (f) return f;
    } else if (contains_ci(clean, "timesnewroman") || contains_ci(clean, "times new roman")) {
        const char *fn = (bold && italic) ? "timesbi.ttf" : (bold ? "timesbd.ttf" : (italic ? "timesi.ttf" : "times.ttf"));
        fz_font *f = load_win_font(ctx, name, fn, 0);
        if (f) return f;
    } else if (contains_ci(clean, "arial") && !contains_ci(clean, "narrow") && !contains_ci(clean, "unicode")) {
        const char *fn = (bold && italic) ? "arialbi.ttf" : (bold ? "arialbd.ttf" : (italic ? "ariali.ttf" : "arial.ttf"));
        fz_font *f = load_win_font(ctx, name, fn, 0);
        if (f) return f;
    } else if (contains_ci(clean, "couriernew") || contains_ci(clean, "courier new")) {
        const char *fn = (bold && italic) ? "courbi.ttf" : (bold ? "courbd.ttf" : (italic ? "couri.ttf" : "cour.ttf"));
        fz_font *f = load_win_font(ctx, name, fn, 0);
        if (f) return f;
    } else if (contains_ci(clean, "segoeuisymbol") || contains_ci(clean, "segoe ui symbol")) {
        fz_font *f = load_win_font(ctx, name, "seguisym.ttf", 0);
        if (f) return f;
    } else if (contains_ci(clean, "segoeui") || contains_ci(clean, "segoe ui")) {
        const char *fn = (bold && italic) ? "segoeuiz.ttf" : (bold ? "segoeuib.ttf" : (italic ? "segoeuii.ttf" : "segoeui.ttf"));
        fz_font *f = load_win_font(ctx, name, fn, 0);
        if (f) return f;
    } else if (contains_ci(clean, "georgia")) {
        const char *fn = (bold && italic) ? "georgiaz.ttf" : (bold ? "georgiab.ttf" : (italic ? "georgiai.ttf" : "georgia.ttf"));
        fz_font *f = load_win_font(ctx, name, fn, 0);
        if (f) return f;
    } else if (contains_ci(clean, "verdana")) {
        const char *fn = (bold && italic) ? "verdanaz.ttf" : (bold ? "verdanab.ttf" : (italic ? "verdanai.ttf" : "verdana.ttf"));
        fz_font *f = load_win_font(ctx, name, fn, 0);
        if (f) return f;
    } else if (contains_ci(clean, "tahoma")) {
        fz_font *f = load_win_font(ctx, name, bold ? "tahomabd.ttf" : "tahoma.ttf", 0);
        if (f) return f;
    } else if (contains_ci(clean, "consolas")) {
        const char *fn = (bold && italic) ? "consolaz.ttf" : (bold ? "consolab.ttf" : (italic ? "consolai.ttf" : "consola.ttf"));
        fz_font *f = load_win_font(ctx, name, fn, 0);
        if (f) return f;
    } else if (contains_ci(clean, "wingdings")) {
        fz_font *f = load_win_font(ctx, name, "wingding.ttf", 0);
        if (f) return f;
    } else if (contains_ci(clean, "webdings")) {
        fz_font *f = load_win_font(ctx, name, "webdings.ttf", 0);
        if (f) return f;
    }

    // 3. Universal Windows GDI exact-face match (handles ANY installed system or per-user font!)
    fz_font *gdi = try_load_gdi_font(ctx, name, clean, bold, italic);
    if (gdi) return gdi;
#endif

    // 4. Uninstalled CJK / Chinese foundry font (e.g. FangZheng FZ*, HanYi HY*, UTF-8/GBK Chinese name):
    //    NEVER let it fall through to Latin Base14 Nimbus (which has zero CJK glyphs and renders blank!).
    if (!needs_exact_metrics && name_looks_cjk(clean)) {
        int ord = FZ_ADOBE_GB;
        if (contains_ci(clean, "cns1") || contains_ci(clean, "big5")) ord = FZ_ADOBE_CNS;
        else if (contains_ci(clean, "japan1")) ord = FZ_ADOBE_JAPAN;
        else if (contains_ci(clean, "korea1")) ord = FZ_ADOBE_KOREA;
        int sans = contains_ci(clean, "hei") || contains_ci(clean, "lth") || contains_ci(clean, "ltz") ||
                   contains_ci(clean, "gothic") || contains_ci(clean, "sans") ||
                   contains_bytes(clean, "\xE9\xBB\x91") || contains_bytes(clean, "\xBA\xDA");
        fz_font *fb = try_load_cjk_by_ordering(ctx, name, ord, !sans, bold || name_hints_bold(clean));
        if (fb) return fb;
    }

    (void)needs_exact_metrics;
    return NULL;
}

static fz_font *zot_load_system_fallback_font(fz_context *ctx, int script, int language, int serif, int bold, int italic) {
    const char *sname = fz_lookup_script_name(ctx, script, language);

    // 1. CJK scripts & languages (Han, Bopomofo, Hiragana, Katakana, Hangul)
    if (language == FZ_LANG_zh || language == FZ_LANG_zh_Hans ||
        (sname && (strcmp(sname, "Han") == 0 || strcmp(sname, "Bopomofo") == 0 || contains_ci(sname, "cjk")))) {
        int ord = FZ_ADOBE_GB;
        if (language == FZ_LANG_zh_Hant) ord = FZ_ADOBE_CNS;
        else if (language == FZ_LANG_ja) ord = FZ_ADOBE_JAPAN;
        else if (language == FZ_LANG_ko) ord = FZ_ADOBE_KOREA;
        fz_font *f = try_load_cjk_by_ordering(ctx, NULL, ord, serif, bold);
        if (f) return f;
    }
    if (language == FZ_LANG_zh_Hant) {
        fz_font *f = try_load_cjk_by_ordering(ctx, NULL, FZ_ADOBE_CNS, serif, bold);
        if (f) return f;
    }
    if (language == FZ_LANG_ja || (sname && (contains_ci(sname, "hiragana") || contains_ci(sname, "katakana")))) {
        fz_font *f = try_load_cjk_by_ordering(ctx, NULL, FZ_ADOBE_JAPAN, serif, bold);
        if (f) return f;
    }
    if (language == FZ_LANG_ko || (sname && contains_ci(sname, "hangul"))) {
        fz_font *f = try_load_cjk_by_ordering(ctx, NULL, FZ_ADOBE_KOREA, serif, bold);
        if (f) return f;
    }

#if defined(_WIN32)
    // 2. Math / Symbols / Common Unicode fallback
    if (sname && (contains_ci(sname, "math") || contains_ci(sname, "symbol") || contains_ci(sname, "common"))) {
        fz_font *f = load_win_font(ctx, NULL, "seguisym.ttf", 0);
        if (f) return f;
        f = load_win_font(ctx, NULL, "cambria.ttc", 1);
        if (f) return f;
    }
    // 3. Broad Unicode Western/Greek/Cyrillic/Hebrew/Arabic/Indic fallback
    if (sname && (contains_ci(sname, "devanagari") || contains_ci(sname, "bengali") || contains_ci(sname, "tamil"))) {
        fz_font *f = load_win_font(ctx, NULL, "Nirmala.ttf", 0);
        if (f) return f;
    }
    if (serif) {
        const char *fn = (bold && italic) ? "timesbi.ttf" : (bold ? "timesbd.ttf" : (italic ? "timesi.ttf" : "times.ttf"));
        fz_font *f = load_win_font(ctx, NULL, fn, 0);
        if (f) return f;
    } else {
        const char *fn = (bold && italic) ? "arialbi.ttf" : (bold ? "arialbd.ttf" : (italic ? "ariali.ttf" : "arial.ttf"));
        fz_font *f = load_win_font(ctx, NULL, fn, 0);
        if (f) return f;
    }
    return load_win_font(ctx, NULL, "segoeui.ttf", 0);
#elif defined(__APPLE__)
    static const FontCandidate kMacFallback[] = {
        {"/System/Library/Fonts/Apple Symbols.ttf", 0},
        {"/System/Library/Fonts/Supplemental/Arial Unicode.ttf", 0},
        {"/System/Library/Fonts/Helvetica.ttc", 0},
        {NULL, 0}
    };
    (void)italic;
    return load_first_candidate(ctx, NULL, kMacFallback);
#else
    static const FontCandidate kLinFallback[] = {
        {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 0},
        {"/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf", 0},
        {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 0},
        {NULL, 0}
    };
    (void)italic;
    return load_first_candidate(ctx, NULL, kLinFallback);
#endif
}

fz_context *zot_new_base_context(size_t max_store, void **locks_out) {
    zot_mutex_t *locks = (zot_mutex_t *)calloc(FZ_LOCK_MAX, sizeof(zot_mutex_t));
    if (!locks) return NULL;
    for (int i = 0; i < FZ_LOCK_MAX; i++) {
        zot_mutex_init(&locks[i]);
    }
    fz_locks_context lctx = { locks, lock_cb, unlock_cb };
    fz_context *ctx = fz_new_context(NULL, &lctx, max_store);
    if (!ctx) {
        for (int i = 0; i < FZ_LOCK_MAX; i++) zot_mutex_destroy(&locks[i]);
        free(locks);
        return NULL;
    }
    fz_set_warning_callback(ctx, silent_warning_cb, NULL);
    fz_install_load_system_font_funcs(
        ctx,
        zot_load_system_font,
        zot_load_system_cjk_font,
        zot_load_system_fallback_font
    );
    fz_try(ctx) {
        fz_register_document_handlers(ctx);
    }
    fz_catch(ctx) {
        fz_drop_context(ctx);
        for (int i = 0; i < FZ_LOCK_MAX; i++) zot_mutex_destroy(&locks[i]);
        free(locks);
        return NULL;
    }
    *locks_out = locks;
    return ctx;
}

void zot_drop_base_context(fz_context *ctx, void *locks) {
    if (ctx) fz_drop_context(ctx);
    if (locks) {
        zot_mutex_t *arr = (zot_mutex_t *)locks;
        for (int i = 0; i < FZ_LOCK_MAX; i++) zot_mutex_destroy(&arr[i]);
        free(arr);
    }
}

fz_context *zot_clone_context(fz_context *base) {
    fz_context *c = fz_clone_context(base);
    if (c) {
        fz_set_warning_callback(c, silent_warning_cb, NULL);
    }
    return c;
}

void zot_drop_cloned_context(fz_context *ctx) {
    if (ctx) fz_drop_context(ctx);
}

fz_document *zot_open_document(
    fz_context *ctx,
    const char *path,
    const char *password,
    int *out_page_count,
    char *err_buf,
    int err_cap
) {
    fz_document *doc = NULL;
    fz_try(ctx) {
        doc = fz_open_document(ctx, path);
        if (fz_needs_password(ctx, doc)) {
            const char *pw = password ? password : "";
            if (!fz_authenticate_password(ctx, doc, pw)) {
                fz_drop_document(ctx, doc);
                doc = NULL;
                fz_throw(ctx, FZ_ERROR_GENERIC, "password authentication failed");
            }
        }
        if (out_page_count) {
            *out_page_count = fz_count_pages(ctx, doc);
        }
    }
    fz_catch(ctx) {
        copy_err(err_buf, err_cap, fz_caught_message(ctx));
        if (doc) {
            fz_drop_document(ctx, doc);
            doc = NULL;
        }
    }
    return doc;
}

void zot_drop_document(fz_context *ctx, fz_document *doc) {
    if (ctx && doc) {
        fz_drop_document(ctx, doc);
    }
}

/* Lightweight passthrough wrapper around fz_list_device that detects whether a page
 * references any PDF Type 3 font (font->t3procs != NULL). Type 3 fonts hold a non-owning
 * pointer to the worker's private pdf_document* and are decoupled (t3procs = NULL -> blank)
 * when that document is closed, so pages with Type 3 fonts must never be cached across
 * threads or past their owning document handle. */
typedef struct {
    fz_device super;
    int *has_type3_out;
} t3_detect_device;

static inline void t3det_scan_text(fz_context *ctx, t3_detect_device *d, const fz_text *text) {
    if (!text || !d->has_type3_out || *d->has_type3_out) return;
    for (const fz_text_span *span = text->head; span; span = span->next) {
        if (span->font && fz_font_t3_procs(ctx, span->font) != NULL) {
            *d->has_type3_out = 1;
            return;
        }
    }
}

static void t3det_fill_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    t3det_scan_text(ctx, (t3_detect_device *)dev, text);
    fz_fill_text(ctx, dev->passthrough, text, ctm, cs, color, alpha, cp);
}

static void t3det_stroke_text(fz_context *ctx, fz_device *dev, const fz_text *text, const fz_stroke_state *stroke, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    t3det_scan_text(ctx, (t3_detect_device *)dev, text);
    fz_stroke_text(ctx, dev->passthrough, text, stroke, ctm, cs, color, alpha, cp);
}

static void t3det_clip_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm, fz_rect scissor) {
    t3det_scan_text(ctx, (t3_detect_device *)dev, text);
    fz_clip_text(ctx, dev->passthrough, text, ctm, scissor);
}

static void t3det_clip_stroke_text(fz_context *ctx, fz_device *dev, const fz_text *text, const fz_stroke_state *stroke, fz_matrix ctm, fz_rect scissor) {
    t3det_scan_text(ctx, (t3_detect_device *)dev, text);
    fz_clip_stroke_text(ctx, dev->passthrough, text, stroke, ctm, scissor);
}

static void t3det_ignore_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm) {
    t3det_scan_text(ctx, (t3_detect_device *)dev, text);
    fz_ignore_text(ctx, dev->passthrough, text, ctm);
}

static fz_device *new_t3_detect_device(fz_context *ctx, fz_device *inner, int *has_type3_out) {
    t3_detect_device *dev = (t3_detect_device *)fz_new_passthrough_device_of_size(ctx, inner, sizeof(t3_detect_device));
    dev->has_type3_out = has_type3_out;
    dev->super.fill_text = t3det_fill_text;
    dev->super.stroke_text = t3det_stroke_text;
    dev->super.clip_text = t3det_clip_text;
    dev->super.clip_stroke_text = t3det_clip_stroke_text;
    dev->super.ignore_text = t3det_ignore_text;
    return (fz_device *)dev;
}

fz_display_list *zot_build_display_list_ex(
    fz_context *ctx,
    fz_document *doc,
    int page_index,
    int include_annots,
    fz_cookie *cookie,
    ZotRect *out_bounds,
    int *out_aborted,
    int *out_has_type3,
    char *err_buf,
    int err_cap
) {
    if (out_aborted) *out_aborted = 0;
    if (out_has_type3) *out_has_type3 = 0;
    if (cookie && cookie->abort) {
        if (out_aborted) *out_aborted = 1;
        return NULL;
    }

    fz_page *page = NULL;
    fz_display_list *dl = NULL;
    fz_device *list_dev = NULL;
    fz_device *dev = NULL;
    int has_type3 = 0;

    fz_var(page);
    fz_var(dl);
    fz_var(list_dev);
    fz_var(dev);
    fz_var(has_type3);

    fz_try(ctx) {
        page = fz_load_page(ctx, doc, page_index);
        fz_rect bounds = fz_bound_page(ctx, page);
        if (out_bounds) {
            out_bounds->x0 = bounds.x0;
            out_bounds->y0 = bounds.y0;
            out_bounds->x1 = bounds.x1;
            out_bounds->y1 = bounds.y1;
        }
        dl = fz_new_display_list(ctx, bounds);
        list_dev = fz_new_list_device(ctx, dl);
        dev = out_has_type3 ? new_t3_detect_device(ctx, list_dev, &has_type3) : fz_keep_device(ctx, list_dev);
        if (include_annots) {
            fz_run_page(ctx, page, dev, fz_identity, cookie);
        } else {
            fz_run_page_contents(ctx, page, dev, fz_identity, cookie);
        }
        fz_close_device(ctx, dev);
        if (cookie && cookie->abort) {
            fz_drop_display_list(ctx, dl);
            dl = NULL;
            if (out_aborted) *out_aborted = 1;
        } else if (out_has_type3) {
            *out_has_type3 = has_type3;
        }
    }
    fz_always(ctx) {
        fz_drop_device(ctx, dev);
        fz_drop_device(ctx, list_dev);
        fz_drop_page(ctx, page);
    }
    fz_catch(ctx) {
        if (cookie && cookie->abort) {
            if (out_aborted) *out_aborted = 1;
        } else {
            copy_err(err_buf, err_cap, fz_caught_message(ctx));
        }
        fz_drop_display_list(ctx, dl);
        return NULL;
    }
    return dl;
}

fz_display_list *zot_build_display_list(
    fz_context *ctx,
    fz_document *doc,
    int page_index,
    int include_annots,
    ZotRect *out_bounds,
    char *err_buf,
    int err_cap
) {
    return zot_build_display_list_ex(ctx, doc, page_index, include_annots, NULL, out_bounds, NULL, NULL, err_buf, err_cap);
}

void zot_drop_display_list(fz_context *ctx, fz_display_list *dl) {
    if (ctx && dl) {
        fz_drop_display_list(ctx, dl);
    }
}

/* ============================================================================
 * Zotero Theme Color Remapping (Light/Sepia/Dark themes, preserving chroma)
 * Maps white paper (L=1) -> theme.bg and black ink (L=0) -> theme.fg,
 * while keeping colored text, equations, and plots visually distinct and legible.
 * ============================================================================ */

static inline float clamp01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline void remap_rgb_float(
    float r, float g, float b,
    float bg_r, float bg_g, float bg_b,
    float fg_r, float fg_g, float fg_b,
    int is_dark,
    float *out_r, float *out_g, float *out_b
) {
    float maxc = r > g ? (r > b ? r : b) : (g > b ? g : b);
    float minc = r < g ? (r < b ? r : b) : (g < b ? g : b);
    float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    float sat = maxc - minc;

    // Neutral gray/black/white: smooth linear ramp between fg (at lum=0) and bg (at lum=1)
    float base_r = fg_r + lum * (bg_r - fg_r);
    float base_g = fg_g + lum * (bg_g - fg_g);
    float base_b = fg_b + lum * (bg_b - fg_b);

    if (sat < 0.02f) {
        *out_r = clamp01(base_r);
        *out_g = clamp01(base_g);
        *out_b = clamp01(base_b);
        return;
    }

    // Preserve chromatic deviation around luminance so colored lines/plots stay recognizable
    float dr = r - lum;
    float dg = g - lum;
    float db = b - lum;

    // In dark mode, mildly boost chroma visibility on dark backgrounds without clipping harshly
    float chroma_scale = is_dark ? 0.92f : 0.95f;
    *out_r = clamp01(base_r + dr * chroma_scale);
    *out_g = clamp01(base_g + dg * chroma_scale);
    *out_b = clamp01(base_b + db * chroma_scale);
}

/* Custom MuPDF filter device for invert_images == 0 (remaps text/vectors, keeps raster images & soft masks intact) */
typedef struct {
    fz_device super;
    fz_device *inner;
    float bg[3];
    float fg[3];
    int is_dark;
    int mask_depth;
} theme_filter_device;

static void map_fz_color(
    fz_context *ctx,
    theme_filter_device *tdev,
    fz_colorspace *cs,
    const float *color,
    fz_color_params color_params,
    float out_rgb[3]
) {
    float rgb[3] = { 0.0f, 0.0f, 0.0f };
    if (cs && color) {
        fz_convert_color(ctx, cs, color, fz_device_rgb(ctx), rgb, NULL, color_params);
    }
    remap_rgb_float(
        rgb[0], rgb[1], rgb[2],
        tdev->bg[0], tdev->bg[1], tdev->bg[2],
        tdev->fg[0], tdev->fg[1], tdev->fg[2],
        tdev->is_dark,
        &out_rgb[0], &out_rgb[1], &out_rgb[2]
    );
}

static void tf_close_device(fz_context *ctx, fz_device *dev) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_close_device(ctx, t->inner);
}

static void tf_drop_device(fz_context *ctx, fz_device *dev) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_drop_device(ctx, t->inner);
}

static void tf_fill_path(fz_context *ctx, fz_device *dev, const fz_path *path, int even_odd, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    theme_filter_device *t = (theme_filter_device *)dev;
    if (t->mask_depth > 0 || !cs || !color) {
        fz_fill_path(ctx, t->inner, path, even_odd, ctm, cs, color, alpha, cp);
        return;
    }
    float mapped[3];
    map_fz_color(ctx, t, cs, color, cp, mapped);
    fz_fill_path(ctx, t->inner, path, even_odd, ctm, fz_device_rgb(ctx), mapped, alpha, cp);
}

static void tf_stroke_path(fz_context *ctx, fz_device *dev, const fz_path *path, const fz_stroke_state *stroke, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    theme_filter_device *t = (theme_filter_device *)dev;
    if (t->mask_depth > 0 || !cs || !color) {
        fz_stroke_path(ctx, t->inner, path, stroke, ctm, cs, color, alpha, cp);
        return;
    }
    float mapped[3];
    map_fz_color(ctx, t, cs, color, cp, mapped);
    fz_stroke_path(ctx, t->inner, path, stroke, ctm, fz_device_rgb(ctx), mapped, alpha, cp);
}

static void tf_clip_path(fz_context *ctx, fz_device *dev, const fz_path *path, int even_odd, fz_matrix ctm, fz_rect scissor) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_clip_path(ctx, t->inner, path, even_odd, ctm, scissor);
}

static void tf_clip_stroke_path(fz_context *ctx, fz_device *dev, const fz_path *path, const fz_stroke_state *stroke, fz_matrix ctm, fz_rect scissor) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_clip_stroke_path(ctx, t->inner, path, stroke, ctm, scissor);
}

static void tf_fill_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    theme_filter_device *t = (theme_filter_device *)dev;
    if (t->mask_depth > 0 || !cs || !color) {
        fz_fill_text(ctx, t->inner, text, ctm, cs, color, alpha, cp);
        return;
    }
    float mapped[3];
    map_fz_color(ctx, t, cs, color, cp, mapped);
    fz_fill_text(ctx, t->inner, text, ctm, fz_device_rgb(ctx), mapped, alpha, cp);
}

static void tf_stroke_text(fz_context *ctx, fz_device *dev, const fz_text *text, const fz_stroke_state *stroke, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    theme_filter_device *t = (theme_filter_device *)dev;
    if (t->mask_depth > 0 || !cs || !color) {
        fz_stroke_text(ctx, t->inner, text, stroke, ctm, cs, color, alpha, cp);
        return;
    }
    float mapped[3];
    map_fz_color(ctx, t, cs, color, cp, mapped);
    fz_stroke_text(ctx, t->inner, text, stroke, ctm, fz_device_rgb(ctx), mapped, alpha, cp);
}

static void tf_clip_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm, fz_rect scissor) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_clip_text(ctx, t->inner, text, ctm, scissor);
}

static void tf_clip_stroke_text(fz_context *ctx, fz_device *dev, const fz_text *text, const fz_stroke_state *stroke, fz_matrix ctm, fz_rect scissor) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_clip_stroke_text(ctx, t->inner, text, stroke, ctm, scissor);
}

static void tf_ignore_text(fz_context *ctx, fz_device *dev, const fz_text *text, fz_matrix ctm) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_ignore_text(ctx, t->inner, text, ctm);
}

static void tf_fill_shade(fz_context *ctx, fz_device *dev, fz_shade *shd, fz_matrix ctm, float alpha, fz_color_params cp) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_fill_shade(ctx, t->inner, shd, ctm, alpha, cp);
}

static void tf_fill_image(fz_context *ctx, fz_device *dev, fz_image *img, fz_matrix ctm, float alpha, fz_color_params cp) {
    theme_filter_device *t = (theme_filter_device *)dev;
    // Keep embedded photos/figures un-inverted when invert_images == 0
    fz_fill_image(ctx, t->inner, img, ctm, alpha, cp);
}

static void tf_fill_image_mask(fz_context *ctx, fz_device *dev, fz_image *img, fz_matrix ctm, fz_colorspace *cs, const float *color, float alpha, fz_color_params cp) {
    theme_filter_device *t = (theme_filter_device *)dev;
    if (t->mask_depth > 0 || !cs || !color) {
        fz_fill_image_mask(ctx, t->inner, img, ctm, cs, color, alpha, cp);
        return;
    }
    float mapped[3];
    map_fz_color(ctx, t, cs, color, cp, mapped);
    fz_fill_image_mask(ctx, t->inner, img, ctm, fz_device_rgb(ctx), mapped, alpha, cp);
}

static void tf_clip_image_mask(fz_context *ctx, fz_device *dev, fz_image *img, fz_matrix ctm, fz_rect scissor) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_clip_image_mask(ctx, t->inner, img, ctm, scissor);
}

static void tf_pop_clip(fz_context *ctx, fz_device *dev) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_pop_clip(ctx, t->inner);
}

static void tf_begin_mask(fz_context *ctx, fz_device *dev, fz_rect area, int luminosity, fz_colorspace *cs, const float *bc, fz_color_params cp) {
    theme_filter_device *t = (theme_filter_device *)dev;
    t->mask_depth++;
    fz_begin_mask(ctx, t->inner, area, luminosity, cs, bc, cp);
}

static void tf_end_mask(fz_context *ctx, fz_device *dev, fz_function *fn) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_end_mask_tr(ctx, t->inner, fn);
    if (t->mask_depth > 0) t->mask_depth--;
}

static void tf_begin_group(fz_context *ctx, fz_device *dev, fz_rect area, fz_colorspace *cs, int isolated, int knockout, int blendmode, float alpha) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_begin_group(ctx, t->inner, area, cs, isolated, knockout, blendmode, alpha);
}

static void tf_end_group(fz_context *ctx, fz_device *dev) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_end_group(ctx, t->inner);
}

static int tf_begin_tile(fz_context *ctx, fz_device *dev, fz_rect area, fz_rect view, float xstep, float ystep, fz_matrix ctm, int id, int doc_id) {
    theme_filter_device *t = (theme_filter_device *)dev;
    return fz_begin_tile_tid(ctx, t->inner, area, view, xstep, ystep, ctm, id, doc_id);
}

static void tf_end_tile(fz_context *ctx, fz_device *dev) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_end_tile(ctx, t->inner);
}

static void tf_render_flags(fz_context *ctx, fz_device *dev, int set, int clear) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_render_flags(ctx, t->inner, set, clear);
}

static void tf_set_default_colorspaces(fz_context *ctx, fz_device *dev, fz_default_colorspaces *dcs) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_set_default_colorspaces(ctx, t->inner, dcs);
}

static void tf_begin_layer(fz_context *ctx, fz_device *dev, const char *name) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_begin_layer(ctx, t->inner, name);
}

static void tf_end_layer(fz_context *ctx, fz_device *dev) {
    theme_filter_device *t = (theme_filter_device *)dev;
    fz_end_layer(ctx, t->inner);
}

static fz_device *new_theme_filter_device(fz_context *ctx, fz_device *inner, const ZotTheme *theme) {
    theme_filter_device *dev = (theme_filter_device *)fz_new_device_of_size(ctx, sizeof(theme_filter_device));
    dev->inner = fz_keep_device(ctx, inner);
    for (int i = 0; i < 3; i++) {
        dev->bg[i] = theme->bg[i] / 255.0f;
        dev->fg[i] = theme->fg[i] / 255.0f;
    }
    float bg_lum = 0.2126f * dev->bg[0] + 0.7152f * dev->bg[1] + 0.0722f * dev->bg[2];
    float fg_lum = 0.2126f * dev->fg[0] + 0.7152f * dev->fg[1] + 0.0722f * dev->fg[2];
    dev->is_dark = bg_lum < fg_lum ? 1 : 0;

    dev->super.close_device = tf_close_device;
    dev->super.drop_device = tf_drop_device;
    dev->super.fill_path = tf_fill_path;
    dev->super.stroke_path = tf_stroke_path;
    dev->super.clip_path = tf_clip_path;
    dev->super.clip_stroke_path = tf_clip_stroke_path;
    dev->super.fill_text = tf_fill_text;
    dev->super.stroke_text = tf_stroke_text;
    dev->super.clip_text = tf_clip_text;
    dev->super.clip_stroke_text = tf_clip_stroke_text;
    dev->super.ignore_text = tf_ignore_text;
    dev->super.fill_shade = tf_fill_shade;
    dev->super.fill_image = tf_fill_image;
    dev->super.fill_image_mask = tf_fill_image_mask;
    dev->super.clip_image_mask = tf_clip_image_mask;
    dev->super.pop_clip = tf_pop_clip;
    dev->super.begin_mask = tf_begin_mask;
    dev->super.end_mask = tf_end_mask;
    dev->super.begin_group = tf_begin_group;
    dev->super.end_group = tf_end_group;
    dev->super.begin_tile = tf_begin_tile;
    dev->super.end_tile = tf_end_tile;
    dev->super.render_flags = tf_render_flags;
    dev->super.set_default_colorspaces = tf_set_default_colorspaces;
    dev->super.begin_layer = tf_begin_layer;
    dev->super.end_layer = tf_end_layer;
    return (fz_device *)dev;
}

static void apply_pixel_theme(unsigned char *rgba, size_t npixels, const ZotTheme *theme) {
    const float inv255 = 1.0f / 255.0f;
    float bg_r = theme->bg[0] * inv255;
    float bg_g = theme->bg[1] * inv255;
    float bg_b = theme->bg[2] * inv255;
    float fg_r = theme->fg[0] * inv255;
    float fg_g = theme->fg[1] * inv255;
    float fg_b = theme->fg[2] * inv255;
    float bg_lum = 0.2126f * bg_r + 0.7152f * bg_g + 0.0722f * bg_b;
    float fg_lum = 0.2126f * fg_r + 0.7152f * fg_g + 0.0722f * fg_b;
    int is_dark = bg_lum < fg_lum ? 1 : 0;
    float span_r = bg_r - fg_r;
    float span_g = bg_g - fg_g;
    float span_b = bg_b - fg_b;
    float chroma_scale = is_dark ? 0.92f : 0.95f;

    // 256-entry L1-resident RGBA LUT for neutral/grayscale pixels (95%+ of PDF pages: paper, text, AA edges!)
    uint32_t gray_lut[256];
    for (int g = 0; g < 256; g++) {
        float lum = g * inv255;
        uint32_t or_ = (uint32_t)(clamp01(fg_r + lum * span_r) * 255.0f + 0.5f);
        uint32_t og_ = (uint32_t)(clamp01(fg_g + lum * span_g) * 255.0f + 0.5f);
        uint32_t ob_ = (uint32_t)(clamp01(fg_b + lum * span_b) * 255.0f + 0.5f);
        gray_lut[g] = or_ | (og_ << 8) | (ob_ << 16) | 0xFF000000u;
    }

    uint32_t *px32 = (uint32_t *)rgba;
    for (size_t i = 0; i < npixels; i++) {
        uint32_t v = px32[i];
        unsigned r = v & 0xFFu;
        unsigned g = (v >> 8) & 0xFFu;
        unsigned b = (v >> 16) & 0xFFu;

        // Ultra-fast exact gray path: single L1 table lookup, zero float ops!
        if (r == g && g == b) {
            px32[i] = gray_lut[r];
            continue;
        }

        unsigned maxc = r > g ? (r > b ? r : b) : (g > b ? g : b);
        unsigned minc = r < g ? (r < b ? r : b) : (g < b ? g : b);
        if (maxc - minc <= 5u) {
            // Matches remap_rgb_float sat < 0.02f threshold using integer BT.709 luminance
            unsigned lum8 = (54u * r + 183u * g + 19u * b + 128u) >> 8;
            if (lum8 > 255u) lum8 = 255u;
            px32[i] = gray_lut[lum8];
            continue;
        }

        float rf = r * inv255;
        float gf = g * inv255;
        float bf = b * inv255;
        float lum = 0.2126f * rf + 0.7152f * gf + 0.0722f * bf;
        float base_r = fg_r + lum * span_r;
        float base_g = fg_g + lum * span_g;
        float base_b = fg_b + lum * span_b;
        uint32_t or_ = (uint32_t)(clamp01(base_r + (rf - lum) * chroma_scale) * 255.0f + 0.5f);
        uint32_t og_ = (uint32_t)(clamp01(base_g + (gf - lum) * chroma_scale) * 255.0f + 0.5f);
        uint32_t ob_ = (uint32_t)(clamp01(base_b + (bf - lum) * chroma_scale) * 255.0f + 0.5f);
        px32[i] = or_ | (og_ << 8) | (ob_ << 16) | 0xFF000000u;
    }
}

int zot_render_display_list(
    fz_context *ctx,
    fz_display_list *dl,
    ZotRect bounds,
    const float m[6],
    int width,
    int height,
    int aa_level,
    const ZotTheme *theme,
    fz_cookie *cookie,
    unsigned char *out_rgba,
    char *err_buf,
    int err_cap
) {
    if (width <= 0 || height <= 0 || !dl || !out_rgba) {
        copy_err(err_buf, err_cap, "invalid render dimensions or arguments");
        return -1;
    }

    fz_pixmap *pix = NULL;
    fz_device *draw_dev = NULL;
    fz_device *run_dev = NULL;
    int status = 0;

    fz_var(pix);
    fz_var(draw_dev);
    fz_var(run_dev);
    fz_var(status);

    fz_try(ctx) {
        if (aa_level >= 0 && aa_level <= 8) {
            fz_set_aa_level(ctx, aa_level);
        }

        fz_irect bbox = { 0, 0, width, height };
        // Rasterize directly into caller's RGBA ArrayBuffer (zero extra 30MB malloc + zero memcpy!).
        // fz_new_pixmap_with_bbox_and_data does NOT free out_rgba when fz_drop_pixmap runs.
        pix = fz_new_pixmap_with_bbox_and_data(ctx, fz_device_rgb(ctx), bbox, NULL, 1, out_rgba);

        int theme_active = theme && theme->enabled &&
                           !(theme->bg[0] == 255 && theme->bg[1] == 255 && theme->bg[2] == 255 &&
                             theme->fg[0] == 0 && theme->fg[1] == 0 && theme->fg[2] == 0);
        int use_device_theme = theme_active && !theme->invert_images;
        int use_pixel_theme = theme_active && theme->invert_images;

        if (use_device_theme) {
            uint32_t *dst32 = (uint32_t *)pix->samples;
            size_t total = (size_t)width * (size_t)height;
            // Little-endian RGBA pixel word (R, G, B, 255)
            uint32_t px = (uint32_t)theme->bg[0] |
                          ((uint32_t)theme->bg[1] << 8) |
                          ((uint32_t)theme->bg[2] << 16) |
                          (0xFFu << 24);
            for (size_t i = 0; i < total; i++) {
                dst32[i] = px;
            }
        } else {
            fz_clear_pixmap_with_value(ctx, pix, 255);
        }

        fz_matrix req = { m[0], m[1], m[2], m[3], m[4], m[5] };
        fz_matrix ctm = (bounds.x0 != 0.0f || bounds.y0 != 0.0f)
            ? fz_concat(fz_translate(-bounds.x0, -bounds.y0), req)
            : req;

        draw_dev = fz_new_draw_device(ctx, fz_identity, pix);
        if (use_device_theme) {
            run_dev = new_theme_filter_device(ctx, draw_dev, theme);
        } else {
            run_dev = fz_keep_device(ctx, draw_dev);
        }

        fz_rect scissor = fz_rect_from_irect(bbox);
        fz_run_display_list(ctx, dl, run_dev, ctm, scissor, cookie);
        fz_close_device(ctx, run_dev);

        if (cookie && cookie->abort) {
            status = 1;
        } else if (use_pixel_theme) {
            apply_pixel_theme(out_rgba, (size_t)width * (size_t)height, theme);
        }
    }
    fz_always(ctx) {
        fz_drop_device(ctx, run_dev);
        fz_drop_device(ctx, draw_dev);
        fz_drop_pixmap(ctx, pix);
    }
    fz_catch(ctx) {
        if (cookie && cookie->abort) {
            status = 1;
        } else {
            copy_err(err_buf, err_cap, fz_caught_message(ctx));
            status = -1;
        }
    }
    return status;
}

void zot_cookie_abort(fz_cookie *cookie) {
    if (cookie) {
        cookie->abort = 1;
    }
}

void zot_shrink_store(fz_context *ctx, unsigned int percent) {
    if (!ctx) return;
    if (percent == 0) {
        fz_empty_store(ctx);
    } else {
        fz_shrink_store(ctx, percent);
    }
}
