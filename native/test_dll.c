#include "zot_dll.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#define TEST_SLEEP_MS(ms) Sleep(ms)
#define TEST_THREAD_RET unsigned __stdcall
#define TEST_THREAD_RETURN return 0
#else
#include <pthread.h>
#include <unistd.h>
#define TEST_SLEEP_MS(ms) usleep((useconds_t)(ms) * 1000u)
#define TEST_THREAD_RET void *
#define TEST_THREAD_RETURN return NULL
#endif

typedef struct {
    void *eng;
    const char *pdf;
    int page_index;
    int ok;
    float ms;
} ThreadJob;

static int write_sample_pdf_utf8(const char *utf8_path) {
#ifdef _WIN32
    wchar_t wpath[MAX_PATH * 2];
    if (MultiByteToWideChar(CP_UTF8, 0, utf8_path, -1, wpath, (int)(sizeof(wpath) / sizeof(wpath[0]))) <= 0) {
        return 0;
    }
    FILE *fp = _wfopen(wpath, L"wb");
#else
    FILE *fp = fopen(utf8_path, "wb");
#endif
    if (!fp) return 0;

    // Build a valid 3-page PDF with vector content on each page and exact xref byte offsets
    const char *streams[3] = {
        "0.1 0.4 0.8 rg 60 650 480 90 re f 0.9 0.2 0.2 RG 4 w 60 120 m 540 600 l S\n",
        "0.2 0.7 0.3 rg 80 500 440 200 re f 0.1 0.1 0.1 RG 3 w 80 460 m 520 120 l S\n",
        "0.8 0.5 0.1 rg 100 300 400 320 re f 0.2 0.2 0.8 RG 5 w 100 200 m 500 680 l S\n",
    };

    long offsets[9] = {0};
    fprintf(fp, "%%PDF-1.4\n%%\xE2\xE3\xCF\xD3\n");

    offsets[1] = ftell(fp);
    fprintf(fp, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");

    offsets[2] = ftell(fp);
    fprintf(fp, "2 0 obj\n<< /Type /Pages /Kids [3 0 R 5 0 R 7 0 R] /Count 3 >>\nendobj\n");

    for (int i = 0; i < 3; i++) {
        int page_obj = 3 + i * 2;
        int content_obj = 4 + i * 2;
        size_t slen = strlen(streams[i]);

        offsets[page_obj] = ftell(fp);
        fprintf(fp,
                "%d 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents %d 0 R >>\nendobj\n",
                page_obj, content_obj);

        offsets[content_obj] = ftell(fp);
        fprintf(fp, "%d 0 obj\n<< /Length %zu >>\nstream\n%sendstream\nendobj\n",
                content_obj, slen, streams[i]);
    }

    long xref_pos = ftell(fp);
    fprintf(fp, "xref\n0 9\n");
    fprintf(fp, "0000000000 65535 f \n");
    for (int id = 1; id <= 8; id++) {
        fprintf(fp, "%010ld 00000 n \n", offsets[id]);
    }
    fprintf(fp, "trailer\n<< /Size 9 /Root 1 0 R >>\nstartxref\n%ld\n%%%%EOF\n", xref_pos);

    fclose(fp);
    return 1;
}

static int delete_utf8_file(const char *utf8_path) {
#ifdef _WIN32
    wchar_t wpath[MAX_PATH * 2];
    if (MultiByteToWideChar(CP_UTF8, 0, utf8_path, -1, wpath, (int)(sizeof(wpath) / sizeof(wpath[0]))) > 0) {
        return DeleteFileW(wpath) ? 1 : 0;
    }
    return 0;
#else
    return unlink(utf8_path) == 0 ? 1 : 0;
#endif
}

static int count_dark_pixels_in_rect(
    const unsigned char *rgba,
    int width,
    int height,
    int x0,
    int y0,
    int x1,
    int y1
) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > width) x1 = width;
    if (y1 > height) y1 = height;
    int dark = 0;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            size_t idx = ((size_t)y * (size_t)width + (size_t)x) * 4;
            if (rgba[idx] < 200 || rgba[idx + 1] < 200 || rgba[idx + 2] < 200) {
                dark++;
            }
        }
    }
    return dark;
}

static int write_cjk_and_mask_pdf_utf8(const char *utf8_path) {
#ifdef _WIN32
    wchar_t wpath[MAX_PATH * 2];
    if (MultiByteToWideChar(CP_UTF8, 0, utf8_path, -1, wpath, (int)(sizeof(wpath) / sizeof(wpath[0]))) <= 0) {
        return 0;
    }
    FILE *fp = _wfopen(wpath, L"wb");
#else
    FILE *fp = fopen(utf8_path, "wb");
#endif
    if (!fp) return 0;

    // Page 1: Latin Base14 "(3)" + non-embedded Adobe-GB1 STSong-Light (UniGB-UTF16-H) + SimHei (GBK-EUC-H)
    const char *p1_stream =
        "0 g\n"
        "BT /F1 36 Tf 50 720 Td ((3)) Tj ET\n"
        "BT /F2 36 Tf 180 720 Td <4E2D65876D4B8BD55B574F53> Tj ET\n"
        "BT /F3 36 Tf 180 560 Td <BADACCE5B2E2CAD4> Tj ET\n";

    // Page 2: Luminosity SoftMask (white=opaque mask) over black rectangle (tests dark-mode mask_depth fix!)
    const char *p2_stream =
        "q /GS1 gs 0 0 0 rg 100 300 300 200 re f Q\n";
    const char *mask_stream =
        "1 1 1 rg 100 300 300 200 re f\n";

    // Page 3: PDF Type 3 font + CIDFont+F1 Identity-H + ToUnicode
    // Tests both Type 3 cross-worker survival after owner worker closes doc (worker_trim + soft trim)
    // and generic Microsoft Print to PDF / Edge non-embedded CIDFont+F1 fallback!
    const char *p3_stream =
        "0 g\n"
        "BT /FT3 48 Tf 100 680 Td (A) Tj ET\n"
        "BT /FCID 36 Tf 100 540 Td <00010002> Tj ET\n";
    const char *t3_glyph_a =
        "1000 0 0 0 800 800 d1\n"
        "100 100 600 600 re f\n";
    const char *tounicode_stream =
        "/CIDInit /ProcSet findresource begin\n"
        "12 dict begin\n"
        "begincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /Adobe-Identity-UCS def\n"
        "/CMapType 2 def\n"
        "1 begincodespacerange\n"
        "<0000> <FFFF>\n"
        "endcodespacerange\n"
        "2 beginbfchar\n"
        "<0001> <4E2D>\n"
        "<0002> <6587>\n"
        "endbfchar\n"
        "endcmap\n"
        "CMapName currentdict /CMap defineresource pop\n"
        "end\n"
        "end\n";

    long offsets[23] = {0};
    fprintf(fp, "%%PDF-1.4\n%%\xE2\xE3\xCF\xD3\n");

    offsets[1] = ftell(fp);
    fprintf(fp, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");

    offsets[2] = ftell(fp);
    fprintf(fp, "2 0 obj\n<< /Type /Pages /Kids [3 0 R 11 0 R 15 0 R] /Count 3 >>\nendobj\n");

    offsets[3] = ftell(fp);
    fprintf(fp,
            "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842]\n"
            "   /Resources << /Font << /F1 5 0 R /F2 6 0 R /F3 8 0 R >> >>\n"
            "   /Contents 4 0 R >>\nendobj\n");

    offsets[4] = ftell(fp);
    fprintf(fp, "4 0 obj\n<< /Length %zu >>\nstream\n%sendstream\nendobj\n", strlen(p1_stream), p1_stream);

    offsets[5] = ftell(fp);
    fprintf(fp, "5 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Times-Roman >>\nendobj\n");

    offsets[6] = ftell(fp);
    fprintf(fp,
            "6 0 obj\n<< /Type /Font /Subtype /Type0 /BaseFont /STSong-Light\n"
            "   /Encoding /UniGB-UTF16-H /DescendantFonts [7 0 R] >>\nendobj\n");

    offsets[7] = ftell(fp);
    fprintf(fp,
            "7 0 obj\n<< /Type /Font /Subtype /CIDFontType0 /BaseFont /STSong-Light\n"
            "   /CIDSystemInfo << /Registry (Adobe) /Ordering (GB1) /Supplement 4 >>\n"
            "   /FontDescriptor 10 0 R /DW 1000 >>\nendobj\n");

    offsets[8] = ftell(fp);
    fprintf(fp,
            "8 0 obj\n<< /Type /Font /Subtype /Type0 /BaseFont /SimHei\n"
            "   /Encoding /GBK-EUC-H /DescendantFonts [9 0 R] >>\nendobj\n");

    offsets[9] = ftell(fp);
    fprintf(fp,
            "9 0 obj\n<< /Type /Font /Subtype /CIDFontType2 /BaseFont /SimHei\n"
            "   /CIDSystemInfo << /Registry (Adobe) /Ordering (GB1) /Supplement 4 >>\n"
            "   /FontDescriptor 10 0 R /DW 1000 >>\nendobj\n");

    offsets[10] = ftell(fp);
    fprintf(fp,
            "10 0 obj\n<< /Type /FontDescriptor /FontName /STSong-Light /Flags 6\n"
            "   /FontBBox [-250 -250 1000 1000] /ItalicAngle 0 /Ascent 880 /Descent -120\n"
            "   /CapHeight 700 /StemV 80 >>\nendobj\n");

    offsets[11] = ftell(fp);
    fprintf(fp,
            "11 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842]\n"
            "   /Resources << /ExtGState << /GS1 13 0 R >> >>\n"
            "   /Contents 12 0 R >>\nendobj\n");

    offsets[12] = ftell(fp);
    fprintf(fp, "12 0 obj\n<< /Length %zu >>\nstream\n%sendstream\nendobj\n", strlen(p2_stream), p2_stream);

    offsets[13] = ftell(fp);
    fprintf(fp,
            "13 0 obj\n<< /Type /ExtGState /SMask << /Type /Mask /S /Luminosity /G 14 0 R >> >>\nendobj\n");

    offsets[14] = ftell(fp);
    fprintf(fp,
            "14 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 595 842]\n"
            "   /Group << /Type /Group /S /Transparency /CS /DeviceRGB >>\n"
            "   /Length %zu >>\nstream\n%sendstream\nendobj\n",
            strlen(mask_stream), mask_stream);

    offsets[15] = ftell(fp);
    fprintf(fp,
            "15 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842]\n"
            "   /Resources << /Font << /FT3 17 0 R /FCID 20 0 R >> >>\n"
            "   /Contents 16 0 R >>\nendobj\n");

    offsets[16] = ftell(fp);
    fprintf(fp, "16 0 obj\n<< /Length %zu >>\nstream\n%sendstream\nendobj\n", strlen(p3_stream), p3_stream);

    offsets[17] = ftell(fp);
    fprintf(fp,
            "17 0 obj\n<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000]\n"
            "   /FontMatrix [0.001 0 0 0.001 0 0] /CharProcs << /A 18 0 R >>\n"
            "   /Encoding 19 0 R /FirstChar 65 /LastChar 65 /Widths [1000] >>\nendobj\n");

    offsets[18] = ftell(fp);
    fprintf(fp, "18 0 obj\n<< /Length %zu >>\nstream\n%sendstream\nendobj\n", strlen(t3_glyph_a), t3_glyph_a);

    offsets[19] = ftell(fp);
    fprintf(fp, "19 0 obj\n<< /Type /Encoding /Differences [65 /A] >>\nendobj\n");

    offsets[20] = ftell(fp);
    fprintf(fp,
            "20 0 obj\n<< /Type /Font /Subtype /Type0 /BaseFont /CIDFont+F1\n"
            "   /Encoding /Identity-H /ToUnicode 22 0 R /DescendantFonts [21 0 R] >>\nendobj\n");

    offsets[21] = ftell(fp);
    fprintf(fp,
            "21 0 obj\n<< /Type /Font /Subtype /CIDFontType2 /BaseFont /CIDFont+F1\n"
            "   /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >>\n"
            "   /FontDescriptor 10 0 R /DW 1000 >>\nendobj\n");

    offsets[22] = ftell(fp);
    fprintf(fp, "22 0 obj\n<< /Length %zu >>\nstream\n%sendstream\nendobj\n", strlen(tounicode_stream), tounicode_stream);

    long xref_pos = ftell(fp);
    fprintf(fp, "xref\n0 23\n");
    fprintf(fp, "0000000000 65535 f \n");
    for (int id = 1; id <= 22; id++) {
        fprintf(fp, "%010ld 00000 n \n", offsets[id]);
    }
    fprintf(fp, "trailer\n<< /Size 23 /Root 1 0 R >>\nstartxref\n%ld\n%%%%EOF\n", xref_pos);

    fclose(fp);
    return 1;
}

static int has_non_white_pixels(const unsigned char *rgba, int width, int height) {
    size_t n = (size_t)width * (size_t)height;
    for (size_t i = 0; i < n; i += 7) {
        if (rgba[i * 4] != 255 || rgba[i * 4 + 1] != 255 || rgba[i * 4 + 2] != 255) {
            return 1;
        }
    }
    return 0;
}

static TEST_THREAD_RET parallel_worker(void *arg) {
    ThreadJob *j = (ThreadJob *)arg;
    void *w = zot_dll_worker_create(j->eng);
    if (!w) TEST_THREAD_RETURN;
    int width = 2000, height = 2600;
    unsigned char *buf = (unsigned char *)malloc((size_t)width * (size_t)height * 4);
    float stats[4] = {0};
    char err[256] = {0};
    int rc = zot_dll_render_rgba(j->eng, w, 100 + j->page_index, j->pdf, "", j->page_index,
                                 width, height, 3.2f, 0, 0, 3.2f, 0, 0, 1, 8, 0, 0, 0, 0,
                                 buf, stats, err, sizeof(err));
    j->ok = (rc == 0 && has_non_white_pixels(buf, width, height));
    j->ms = stats[0];
    free(buf);
    zot_dll_worker_destroy(w);
    TEST_THREAD_RETURN;
}

int main(void) {
    printf("DLL MuPDF version: %s\n", zot_dll_version());

    char temp_utf8[1024] = {0};
    unsigned long pid_num = 0;
#ifdef _WIN32
    wchar_t wtemp[MAX_PATH];
    DWORD tlen = GetTempPathW(MAX_PATH, wtemp);
    if (tlen == 0 || tlen >= MAX_PATH) {
        printf("GetTempPathW failed\n");
        return 1;
    }
    if (WideCharToMultiByte(CP_UTF8, 0, wtemp, -1, temp_utf8, sizeof(temp_utf8), NULL, NULL) <= 0) {
        printf("WideCharToMultiByte failed\n");
        return 1;
    }
    pid_num = (unsigned long)GetCurrentProcessId();
#else
    const char *td = getenv("TMPDIR");
    if (!td || !td[0]) td = "/tmp";
    size_t tdlen = strlen(td);
    if (tdlen > 0 && td[tdlen - 1] == '/') {
        snprintf(temp_utf8, sizeof(temp_utf8), "%s", td);
    } else {
        snprintf(temp_utf8, sizeof(temp_utf8), "%s/", td);
    }
    pid_num = (unsigned long)getpid();
#endif

    char pdf_path[1280];
    char cn_path[1280];
    snprintf(pdf_path, sizeof(pdf_path), "%szot_mupdf_test_%lu.pdf", temp_utf8, pid_num);
    // UTF-8 Chinese filename: 测试文档
    snprintf(cn_path, sizeof(cn_path), "%szot_mupdf_\xe6\xb5\x8b\xe8\xaf\x95\xe6\x96\x87\xe6\xa1\xa3_%lu.pdf",
             temp_utf8, pid_num);

    const char *env_pdf = getenv("ZOT_TEST_PDF");
    int created_main = 0;
    if (!env_pdf || !env_pdf[0]) {
        if (!write_sample_pdf_utf8(pdf_path)) {
            printf("Failed to write temp test PDF\n");
            return 1;
        }
        created_main = 1;
    } else {
        snprintf(pdf_path, sizeof(pdf_path), "%s", env_pdf);
    }
    if (!write_sample_pdf_utf8(cn_path)) {
        printf("Failed to write Chinese UTF-8 temp PDF\n");
        if (created_main) delete_utf8_file(pdf_path);
        return 1;
    }

    void *eng = zot_dll_engine_acquire(96, 96, 1);
    if (!eng) {
        printf("acquire failed\n");
        if (created_main) delete_utf8_file(pdf_path);
        delete_utf8_file(cn_path);
        return 1;
    }
    void *w = zot_dll_worker_create(eng);
    if (!w) {
        printf("worker failed\n");
        zot_dll_engine_release(eng);
        if (created_main) delete_utf8_file(pdf_path);
        delete_utf8_file(cn_path);
        return 1;
    }

    int width = 2200, height = 2850;
    unsigned char *rgba = (unsigned char *)malloc((size_t)width * (size_t)height * 4);
    float stats[4] = {0};
    char err[256] = {0};

    int rc1 = zot_dll_render_rgba(eng, w, 1, pdf_path, "", 0, width, height,
                                  3.69f, 0, 0, 3.38f, 0, 0, 1, 8, 0, 0, 0, 0,
                                  rgba, stats, err, sizeof(err));
    int px1 = (rc1 == 0) ? has_non_white_pixels(rgba, width, height) : 0;
    printf("Cold 4K HiDPI direct-write (2200x2850, 25.1MB): rc=%d, px=%d, ms=%.2f, tier=%.0f, page=%.1fx%.1f, err=%s\n",
           rc1, px1, stats[0], stats[1], stats[2], stats[3], err);

    int rc2 = zot_dll_render_rgba(eng, w, 2, pdf_path, "", 0, width, height,
                                  3.69f, 0, 0, 3.38f, 0, 0, 1, 8, 0, 0, 0, 0,
                                  rgba, stats, err, sizeof(err));
    int tier2_ok = (rc2 == 0 && (int)(stats[1] + 0.5f) == 1);
    printf("Warm 4K HiDPI DL hit (zero redundant fg pix copy): rc=%d, ms=%.2f, tier=%.0f\n",
           rc2, stats[0], stats[1]);

    // Wait 300ms for low-priority background pre-render of page 2 (index 1)
    TEST_SLEEP_MS(300);
    int rc3 = zot_dll_render_rgba(eng, w, 3, pdf_path, "", 1, width, height,
                                  3.69f, 0, 0, 3.38f, 0, 0, 1, 8, 0, 0, 0, 0,
                                  rgba, stats, err, sizeof(err));
    int px3 = (rc3 == 0) ? has_non_white_pixels(rgba, width, height) : 0;
    int tier3_ok = (rc3 == 0 && (int)(stats[1] + 0.5f) == 2);
    printf("Pre-rendered 4K HiDPI next page (p2 PIX hit): rc=%d, px=%d, ms=%.2f, tier=%.0f\n",
           rc3, px3, stats[0], stats[1]);

    // Test lock-free parallel rendering on 3 simultaneous foreground threads for the SAME PDF
    zot_dll_engine_evict(eng);
    ThreadJob jobs[3] = {
        { eng, pdf_path, 0, 0, 0 },
        { eng, pdf_path, 1, 0, 0 },
        { eng, pdf_path, 2, 0, 0 },
    };
#ifdef _WIN32
    HANDLE hs[3];
    for (int i = 0; i < 3; i++) {
        hs[i] = (HANDLE)_beginthreadex(NULL, 0, parallel_worker, &jobs[i], 0, NULL);
    }
    WaitForMultipleObjects(3, hs, TRUE, 15000);
    int par_ok = 1;
    for (int i = 0; i < 3; i++) {
        CloseHandle(hs[i]);
        if (!jobs[i].ok) par_ok = 0;
    }
#else
    pthread_t ths[3];
    for (int i = 0; i < 3; i++) {
        pthread_create(&ths[i], NULL, parallel_worker, &jobs[i]);
    }
    int par_ok = 1;
    for (int i = 0; i < 3; i++) {
        pthread_join(ths[i], NULL);
        if (!jobs[i].ok) par_ok = 0;
    }
#endif
    printf("3-thread lock-free parallel same-PDF render: ok=%d (p1=%.1fms, p2=%.1fms, p3=%.1fms)\n",
           par_ok, jobs[0].ms, jobs[1].ms, jobs[2].ms);

    // Test Chinese UTF-8 filename + repeated direct-write reuse into same rgba buffer
    int rc4 = zot_dll_render_rgba(eng, w, 4, cn_path, "", 0, 1600, 1200,
                                  1.5f, 0, 0, 1.5f, 0, 0, 1, 8, 0, 0, 0, 0,
                                  rgba, stats, err, sizeof(err));
    int px4 = (rc4 == 0) ? has_non_white_pixels(rgba, 1600, 1200) : 0;
    printf("Chinese UTF-8 path PDF: rc=%d, px=%d, ms=%.2f, page=%.1fx%.1f, err=%s\n",
           rc4, px4, stats[0], stats[2], stats[3], err);

    // Test dark-mode LUT pixel theme (invert_images=1) & device theme (invert_images=0) at 4K HiDPI
    int rc_dark1 = zot_dll_render_rgba(eng, w, 7, pdf_path, "", 0, width, height,
                                       3.69f, 0, 0, 3.38f, 0, 0, 1, 8, 1, 0x1E1E1E, 0xE5E5E5, 1,
                                       rgba, stats, err, sizeof(err));
    int dark1_bg_ok = (rc_dark1 == 0 && rgba[0] == 0x1E && rgba[1] == 0x1E && rgba[2] == 0x1E && rgba[3] == 255);
    printf("Dark-mode 4K LUT (invertImages=1, 2200x2850): rc=%d, bg_ok=%d, ms=%.2f, err=%s\n",
           rc_dark1, dark1_bg_ok, stats[0], err);

    int rc_dark0 = zot_dll_render_rgba(eng, w, 8, pdf_path, "", 0, width, height,
                                       3.69f, 0, 0, 3.38f, 0, 0, 1, 8, 1, 0x1E1E1E, 0xE5E5E5, 0,
                                       rgba, stats, err, sizeof(err));
    int dark0_bg_ok = (rc_dark0 == 0 && rgba[0] == 0x1E && rgba[1] == 0x1E && rgba[2] == 0x1E && rgba[3] == 255);
    printf("Dark-mode 4K Device (invertImages=0, 2200x2850): rc=%d, bg_ok=%d, ms=%.2f, err=%s\n",
           rc_dark0, dark0_bg_ok, stats[0], err);

    // Test fast native thumbnail renderer
    float tstats[4] = {0};
    int rc5 = zot_dll_render_thumb_rgba(eng, w, 5, pdf_path, "", 0, 240, 520, 4, 0, 0, 0, 0,
                                        rgba, tstats, err, sizeof(err));
    int px5 = (rc5 == 0) ? has_non_white_pixels(rgba, (int)tstats[1], (int)tstats[2]) : 0;
    printf("Native thumbnail (240w): rc=%d, px=%d, ms=%.2f, dims=%.0fx%.0f, aspect=%.3f, err=%s\n",
           rc5, px5, tstats[0], tstats[1], tstats[2], tstats[3], err);

    // Test non-embedded CJK CIDFonts (STSong-Light UniGB-UTF16-H + SimHei GBK-EUC-H) & dark-mode SoftMask preservation
    char cjk_path[1280];
    snprintf(cjk_path, sizeof(cjk_path), "%szot_mupdf_cjk_mask_%lu.pdf", temp_utf8, pid_num);
    int cjk_written = write_cjk_and_mask_pdf_utf8(cjk_path);
    int cjk_ok = 0;
    int mask_ok = 0;
    int type3_ok = 0;
    if (cjk_written) {
        int cw = 595, ch = 842;
        int rc_cjk = zot_dll_render_rgba(eng, w, 9, cjk_path, "", 0, cw, ch,
                                         1.0f, 0, 0, 1.0f, 0, 0, 1, 8, 0, 0, 0, 0,
                                         rgba, stats, err, sizeof(err));
        int latin_px = (rc_cjk == 0) ? count_dark_pixels_in_rect(rgba, cw, ch, 40, 70, 140, 150) : 0;
        int song_px  = (rc_cjk == 0) ? count_dark_pixels_in_rect(rgba, cw, ch, 170, 70, 520, 150) : 0;
        int hei_px   = (rc_cjk == 0) ? count_dark_pixels_in_rect(rgba, cw, ch, 170, 230, 520, 310) : 0;
#if defined(_WIN32) || defined(__APPLE__)
        cjk_ok = (rc_cjk == 0 && latin_px > 20 && song_px > 200 && hei_px > 200);
#else
        cjk_ok = (rc_cjk == 0 && latin_px > 20);
#endif
        printf("Non-embedded CJK CIDFonts (STSong-Light + SimHei): rc=%d, latin=%d, song=%d, hei=%d, ok=%d, ms=%.2f, err=%s\n",
               rc_cjk, latin_px, song_px, hei_px, cjk_ok, stats[0], err);

        // Page 2: dark-mode device theme (invertImages=0) with white Luminosity SoftMask over black rect
        // Center of rect [100..400, pdf_y 300..500] => canvas x=250, y=842-400=442
        int rc_mask = zot_dll_render_rgba(eng, w, 10, cjk_path, "", 1, cw, ch,
                                          1.0f, 0, 0, 1.0f, 0, 0, 1, 8, 1, 0x1E1E1E, 0xE5E5E5, 0,
                                          rgba, stats, err, sizeof(err));
        size_t mid = ((size_t)442 * (size_t)cw + (size_t)250) * 4;
        mask_ok = (rc_mask == 0 && rgba[0] == 0x1E && rgba[mid] >= 0xD8 && rgba[mid + 1] >= 0xD8 && rgba[mid + 2] >= 0xD8);
        printf("Dark-mode SoftMask preservation (invertImages=0): rc=%d, bg=0x%02X, masked_fg=0x%02X, ok=%d, err=%s\n",
               rc_mask, rgba[0], rgba[mid], mask_ok, err);

        // Page 3: Type 3 font + CIDFont+F1 Identity-H + ToUnicode across worker doc close + soft trim!
        // Regression for EWD539_ZH.pdf: Type 3 font must NEVER lose glyphs after w1 closes doc or soft trim runs.
        int rc_t3_1 = zot_dll_render_rgba(eng, w, 11, cjk_path, "", 2, cw, ch,
                                          1.0f, 0, 0, 1.0f, 0, 0, 1, 8, 0, 0, 0, 0,
                                          rgba, stats, err, sizeof(err));
        int t3_px1 = (rc_t3_1 == 0) ? count_dark_pixels_in_rect(rgba, cw, ch, 90, 110, 180, 180) : 0;
        int cid_px1 = (rc_t3_1 == 0) ? count_dark_pixels_in_rect(rgba, cw, ch, 90, 260, 260, 330) : 0;
        zot_dll_worker_trim(w);
        zot_dll_engine_trim(eng, 0);
        void *w2 = zot_dll_worker_create(eng);
        int t3_px2 = 0;
        int rc_t3_2 = -1;
        if (w2) {
            rc_t3_2 = zot_dll_render_rgba(eng, w2, 12, cjk_path, "", 2, cw, ch,
                                          1.0f, 0, 0, 1.0f, 0, 0, 1, 8, 0, 0, 0, 0,
                                          rgba, stats, err, sizeof(err));
            t3_px2 = (rc_t3_2 == 0) ? count_dark_pixels_in_rect(rgba, cw, ch, 90, 110, 180, 180) : 0;
            zot_dll_worker_destroy(w2);
        }
#if defined(_WIN32) || defined(__APPLE__)
        type3_ok = (rc_t3_1 == 0 && rc_t3_2 == 0 && t3_px1 > 400 && t3_px2 == t3_px1 && cid_px1 > 120);
#else
        type3_ok = (rc_t3_1 == 0 && rc_t3_2 == 0 && t3_px1 > 400 && t3_px2 == t3_px1);
#endif
        printf("Type 3 survival after worker_trim+soft_trim & CIDFont+F1: rc1=%d, rc2=%d, t3=%d->%d, cidF1=%d, ok=%d, err=%s\n",
               rc_t3_1, rc_t3_2, t3_px1, t3_px2, cid_px1, type3_ok, err);

        zot_dll_engine_evict_path(eng, cjk_path);
        zot_dll_worker_trim(w);
        TEST_SLEEP_MS(30);
        delete_utf8_file(cjk_path);
    }

    // Test per-path eviction + worker trim + soft/aggressive memory trim
    zot_dll_engine_evict_path(eng, cn_path);
    zot_dll_worker_trim(w);
    TEST_SLEEP_MS(50);
    int del_cn_ok = delete_utf8_file(cn_path);
    zot_dll_engine_trim(eng, 0);
    zot_dll_engine_trim(eng, 1);
    int rc6 = zot_dll_render_rgba(eng, w, 6, pdf_path, "", 0, 1200, 1600,
                                  2.0f, 0, 0, 2.0f, 0, 0, 1, 8, 0, 0, 0, 0,
                                  rgba, stats, err, sizeof(err));
    int px6 = (rc6 == 0) ? has_non_white_pixels(rgba, 1200, 1600) : 0;
    printf("Post-evict/trim re-render & unlocked delete: del_cn_ok=%d, rc=%d, px=%d, ms=%.2f, err=%s\n",
           del_cn_ok, rc6, px6, stats[0], err);

    free(rgba);
    zot_dll_worker_destroy(w);
    zot_dll_engine_release(eng);

    if (created_main) delete_utf8_file(pdf_path);
    if (!del_cn_ok) delete_utf8_file(cn_path);

    return (rc1 == 0 && px1 && tier2_ok && tier3_ok && px3 && rc4 == 0 && px4 &&
            dark1_bg_ok && dark0_bg_ok && rc5 == 0 && px5 && cjk_ok && mask_ok && type3_ok &&
            rc6 == 0 && px6 && del_cn_ok && par_ok) ? 0 : 1;
}
