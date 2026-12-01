/*
 * player.c — общий плеер PureFox для стриминговых служб (ymusicd — Яндекс Музыка, zvukd — Звук).
 *
 * Не отдельный модуль: файл службы задаёт макросы и подключает его через #include, а потом
 * определяет то, что зависит от службы (ниже — «служба даёт»). Всё static, одна единица трансляции.
 *
 * Здесь: соединения libcurl, поток файла трека из CDN в окно в памяти (с расшифровкой
 * AES-128-CTR, если служба дала ключ), начала соседних треков заранее, декодеры (libFLAC,
 * FLAC в MP4, libmad), вывод в ALSA без пересчёта и без остановки потока на паузе, soxr
 * 48 -> 44,1 кГц для плат без генератора 48 кГц, очередь и поток плеера, HTTP-сервер API
 * и общие адреса: /now, /queue (GET), /next /prev /toggle /play /pause /stop /seek, /output.
 *
 * Служба задаёт до #include:
 *   CORE_NAME     имя в журнале и в GET /         ("ymusicd")
 *   CORE_VERSION  версия                          ("2.0")
 *   CORE_TITLE    название для сообщений          ("Яндекс Музыка")
 *   CORE_SVC      ключ плеера в handle_service.php ("ymusic")
 *   CORE_PORT     порт API                         (6601)
 *   CORE_DIR      папка настроек: token, quality   ("/var/lib/ymusic")
 *   CORE_TMP      служебные файлы                  ("/tmp/ymusic")
 *   CORE_ACTIVE   1 — служба работает всегда и играет только с файлом CORE_TMP/active
 *                 (его ставит /etc/rc.pure/S95<svc>); 0 — процесс живёт, только пока плеер выбран
 *   USER_AGENT    для CDN
 *   CORE_COOKIES  1 — запросы к CDN с куками (общая банка в памяти), как браузер: нужно, если
 *                 перед службой защита от ботов, что ставит куку и переадресует (по умолчанию 0)
 * Служба даёт (определяет после #include):
 *   get_quality, file_info, track_fields, h_queue_post, prov_ctl, main (с core_run)
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <alsa/asoundlib.h>
#include <curl/curl.h>
#include <FLAC/stream_decoder.h>
#include <mad.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/hmac.h>
#include <soxr.h>

#include "cJSON.h"

#ifndef CORE_COOKIES
#define CORE_COOKIES    0
#endif

/* мелочи, что нужны не каждой службе */
#define MAYBE_UNUSED    __attribute__((unused))

#define MAX_CLIENTS     24
#define INFO_TTL        300                                   /* с, кэш ссылок на файлы */
#define MAX_QUEUE       500                                   /* треков за раз в очередь */
#define MAX_LIST        1000                                  /* треков в «Мне нравится» и плейлисте */

/* ---------- настройки ---------- */
static const char *g_listen  = "0.0.0.0";
static int         g_port    = CORE_PORT;
static const char *g_token_f = CORE_DIR "/token";
static const char *g_qual_f  = CORE_DIR "/quality";
static const char *g_dev     = "default";            /* ALSA */
static const char *g_i2s_f   = "/etc/i2s.conf";      /* RESAMPLE_48=1 — нет генератора 48 кГц */
static const char *g_cover_d = CORE_TMP;
static char        g_active_f[300];                   /* <g_cover_d>/active — служба выбрана плеером (CORE_ACTIVE) */
static int         g_verbose = 0;

static volatile int g_clients = 0;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* Общие для всех запросов соединения, DNS и TLS-сессии: новое HTTPS-соединение
 * на этом процессоре стоит ~0,5 с (в основном подготовка TLS), повторное — ~30 мс */
static CURLSH *g_share;
static pthread_mutex_t g_share_mx[CURL_LOCK_DATA_LAST];

static void share_lock(CURL *h, curl_lock_data d, curl_lock_access a, void *u)
{
    (void)h; (void)a; (void)u;
    pthread_mutex_lock(&g_share_mx[d]);
}

static void share_unlock(CURL *h, curl_lock_data d, void *u)
{
    (void)h; (void)u;
    pthread_mutex_unlock(&g_share_mx[d]);
}

static void share_init(void)
{
    for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) pthread_mutex_init(&g_share_mx[i], NULL);
    g_share = curl_share_init();
    if (!g_share) return;
    curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, share_lock);
    curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, share_unlock);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT);
    /* куки — общие, но только у запросов, что включили их (CURLOPT_COOKIEFILE, CORE_COOKIES) */
    curl_share_setopt(g_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
}

static void logm(int verbose_only, const char *fmt, ...)
{
    if (verbose_only && !g_verbose) return;
    char ts[32];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(ts, sizeof ts, "%H:%M:%S", &tm);
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s " CORE_NAME ": ", ts);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---------- мелочи ---------- */
static int read_small_file(const char *path, char *buf, size_t sz)
{
    FILE *f = fopen(path, "r");
    if (!f) { buf[0] = 0; return -1; }
    size_t n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = 0;
    while (n && isspace((unsigned char)buf[n - 1])) buf[--n] = 0;
    size_t s = 0;
    while (buf[s] && isspace((unsigned char)buf[s])) s++;
    if (s) memmove(buf, buf + s, n - s + 1);
    return 0;
}

static void get_token(char *tok, size_t sz)
{
    read_small_file(g_token_f, tok, sz);
    for (char *p = tok; *p; p++)                 /* токен — одна строка без пробелов */
        if (isspace((unsigned char)*p)) { *p = 0; break; }
}
typedef struct { char *p; size_t n, cap; } buf_t;

static int buf_add(buf_t *b, const void *d, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 4096;
        while (c < b->n + n + 1) c *= 2;
        if (c > 32u * 1024 * 1024) return -1;   /* ответ API больше 32 МБ — что-то не так */
        char *np = realloc(b->p, c);
        if (!np) return -1;
        b->p = np; b->cap = c;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
    b->p[b->n] = 0;
    return 0;
}

static size_t cb_mem(char *d, size_t s, size_t n, void *u)
{
    return buf_add((buf_t *)u, d, s * n) ? 0 : s * n;
}

static int send_all(int fd, const void *d, size_t n)
{
    const char *p = d;
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int sendf(int fd, const char *fmt, ...)
{
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n >= sizeof tmp) n = sizeof tmp - 1;
    return send_all(fd, tmp, (size_t)n);
}

static void reply(int fd, int code, const char *ctype, const char *body, size_t len)
{
    const char *txt = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 401 ? "Unauthorized" :
                      code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 405 ? "Method Not Allowed" :
                      code == 502 ? "Bad Gateway" : code == 503 ? "Service Unavailable" : "Error";
    sendf(fd, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
              "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, txt, ctype, len);
    if (len) send_all(fd, body, len);
}

static void reply_json_err(int fd, int code, const char *msg)
{
    char b[512];
    int n = snprintf(b, sizeof b, "{\"error\":{\"name\":\"" CORE_NAME "\",\"message\":\"%s\"}}", msg);
    reply(fd, code, "application/json; charset=utf-8", b, (size_t)n);
}

MAYBE_UNUSED static char *url_esc(const char *s)
{
    CURL *c = curl_easy_init();
    char *e = c ? curl_easy_escape(c, s, 0) : NULL;
    char *r = e ? strdup(e) : strdup("");
    if (e) curl_free(e);
    if (c) curl_easy_cleanup(c);
    return r;
}

/* значение параметра запроса (?a=1&b=2), декодированное; 0 — нет такого */
static int query_get(const char *q, const char *key, char *out, size_t sz)
{
    size_t kl = strlen(key);
    out[0] = 0;
    if (!q) return 0;
    const char *p = q;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > kl && !strncmp(p, key, kl) && p[kl] == '=') {
            size_t j = 0;
            for (size_t i = kl + 1; i < seg && j + 1 < sz; i++) {
                char c = p[i];
                if (c == '+') c = ' ';
                else if (c == '%' && i + 2 < seg + 1 && isxdigit((unsigned char)p[i + 1]) &&
                         isxdigit((unsigned char)p[i + 2])) {
                    char h[3] = { p[i + 1], p[i + 2], 0 };
                    c = (char)strtol(h, NULL, 16);
                    i += 2;
                }
                out[j++] = c;
            }
            out[j] = 0;
            return 1;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

MAYBE_UNUSED static void iso_now(char *b, size_t sz)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    size_t n = strftime(b, sz, "%Y-%m-%dT%H:%M:%S", &tm);
    snprintf(b + n, sz - n, ".%03ldZ", ts.tv_nsec / 1000000);
}
/* ---------- ссылка на файл трека ---------- */
typedef struct {
    char tid[32], quality[12], codec[16], transport[12], key[72];
    char url[2048];
    time_t t;
} finfo_t;

static finfo_t g_cache[24];

/* ссылка больше не свежая, но остаётся запасной: у ссылок CDN свой срок (дни), и если
 * API не ответит, лучше попробовать прежнюю, чем бросить трек */
static void cache_expire(const char *tid)
{
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < sizeof g_cache / sizeof g_cache[0]; i++)
        if (!strcmp(g_cache[i].tid, tid)) g_cache[i].t = 0;
    pthread_mutex_unlock(&g_lock);
}

/* ссылка из кэша не старше max_age с (max_age < 0 — любая): 1 — есть */
static int cache_get(const char *tid, const char *q, long max_age, finfo_t *fi)
{
    time_t now = time(NULL);
    int r = 0;
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < sizeof g_cache / sizeof g_cache[0] && !r; i++)
        if (!strcmp(g_cache[i].tid, tid) && !strcmp(g_cache[i].quality, q) &&
            (max_age < 0 || now - g_cache[i].t < max_age)) {
            *fi = g_cache[i];
            r = 1;
        }
    pthread_mutex_unlock(&g_lock);
    return r;
}

/* свежая ссылка — в кэш вместо самой старой */
static void cache_put(const finfo_t *fi)
{
    pthread_mutex_lock(&g_lock);
    size_t oldest = 0;
    for (size_t i = 0; i < sizeof g_cache / sizeof g_cache[0]; i++) {
        if (!g_cache[i].tid[0]) { oldest = i; break; }
        if (g_cache[i].t < g_cache[oldest].t) oldest = i;
    }
    g_cache[oldest] = *fi;
    pthread_mutex_unlock(&g_lock);
}

/* служба даёт: качество (ключ кэша) и ссылку на файл трека; transport "encraw" и key (32 hex) —
 * файл зашифрован AES-128-CTR */
static const char *get_quality(char *buf, size_t sz);
static int file_info(const char *tid, finfo_t *fi, char *err, size_t esz);


/* ---------- поток трека: CDN -> (расшифровка) ---------- */
typedef struct {
    int failed;
    long status;                 /* статус текущего ответа CDN */
    long long cr_start;          /* начало из Content-Range */
    long long clen;              /* Content-Length текущего ответа */
    long long total;             /* полный размер файла, если известен */
    long long fetch_from;        /* с какого смещения просили CDN в этом запросе */
    int fetch_started;           /* первый кусок тела этого запроса уже был */
    long long skip;              /* CDN не выполнил Range: столько байт выбросить */
    EVP_CIPHER_CTX *ctx;
    unsigned char key[16];
    int enc;
} stream_t;

static int ctr_init(stream_t *s, long long offset)
{
    if (!s->enc) return 0;
    unsigned char iv[16] = {0};
    unsigned long long blk = (unsigned long long)offset / 16;
    for (int i = 15; i >= 8 && blk; i--, blk >>= 8) iv[i] = (unsigned char)(blk & 0xff);
    if (!s->ctx) s->ctx = EVP_CIPHER_CTX_new();
    if (!s->ctx || !EVP_DecryptInit_ex(s->ctx, EVP_aes_128_ctr(), NULL, s->key, iv)) return -1;
    int skip = (int)(offset % 16), ol;
    unsigned char z[16] = {0}, o[32];
    if (skip && !EVP_DecryptUpdate(s->ctx, o, &ol, z, skip)) return -1;
    return 0;
}

static size_t cb_hdr(char *d, size_t sz, size_t n, void *u)
{
    stream_t *s = u;
    size_t len = sz * n;
    if (len >= 5 && !strncasecmp(d, "HTTP/", 5)) {        /* новый ответ (в т.ч. после редиректа) */
        s->status = 0; s->cr_start = 0; s->clen = -1;
        const char *sp = memchr(d, ' ', len);
        if (sp) s->status = strtol(sp + 1, NULL, 10);
    } else if (len > 15 && !strncasecmp(d, "Content-Length:", 15)) {
        s->clen = strtoll(d + 15, NULL, 10);
    } else if (len > 14 && !strncasecmp(d, "Content-Range:", 14)) {
        /* Content-Range: bytes 100-999/1000 */
        const char *p = d + 14;
        while (p < d + len && !isdigit((unsigned char)*p)) p++;
        s->cr_start = strtoll(p, NULL, 10);
        const char *sl = memchr(d, '/', len);
        if (sl && isdigit((unsigned char)sl[1])) s->total = strtoll(sl + 1, NULL, 10);
    }
    return len;
}

/* шифр и ключ потока по ссылке на файл */
static void stream_setup(stream_t *s, const finfo_t *fi)
{
    s->enc = !strcmp(fi->transport, "encraw") && strlen(fi->key) == 32;
    if (s->enc)
        for (int k = 0; k < 16; k++) {
            char h[3] = { fi->key[2 * k], fi->key[2 * k + 1], 0 };
            s->key[k] = (unsigned char)strtol(h, NULL, 16);
        }
}

/* Начала соседних треков очереди (уже расшифрованные) в памяти: «дальше» и
 * «назад» плеер начинает сразу, а соединение с CDN для остального (~0,5–1 с
 * на этом процессоре) открывается, пока играет начало */
#define PRE_BYTES (512 * 1024)
typedef struct {
    char tid[32], quality[12], codec[16];
    unsigned char *data;
    size_t len;
    long long total;
    time_t t;
} pre_t;
static pre_t g_pre[4];

static int pre_have(const char *tid, const char *q)
{
    int r = 0;
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < sizeof g_pre / sizeof g_pre[0] && !r; i++)
        r = g_pre[i].data && !strcmp(g_pre[i].tid, tid) && !strcmp(g_pre[i].quality, q);
    pthread_mutex_unlock(&g_lock);
    return r;
}

/* копия начала трека (data — освободить) или 0 */
static int pre_take(const char *tid, pre_t *out)
{
    char qb[16];
    const char *q = get_quality(qb, sizeof qb);
    int r = 0;
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < sizeof g_pre / sizeof g_pre[0]; i++)
        if (g_pre[i].data && !strcmp(g_pre[i].tid, tid) && !strcmp(g_pre[i].quality, q)) {
            *out = g_pre[i];
            out->data = malloc(g_pre[i].len);
            if (out->data) { memcpy(out->data, g_pre[i].data, g_pre[i].len); r = 1; }
            break;
        }
    pthread_mutex_unlock(&g_lock);
    return r;
}

static size_t cb_pre(char *d, size_t sz, size_t n, void *u)
{
    buf_t *b = u;
    size_t len = sz * n, k = b->n + len > PRE_BYTES ? PRE_BYTES - b->n : len;
    if (k && buf_add(b, d, k)) return 0;
    return k == len ? len : 0;                 /* CDN не выполнил Range — хватит */
}

static void pre_fill(const char *tid)
{
    char qb[16], err[300], range[32];
    const char *q = get_quality(qb, sizeof qb);
    if (pre_have(tid, q)) return;
    finfo_t fi;
    if (file_info(tid, &fi, err, sizeof err)) return;
    stream_t s;
    memset(&s, 0, sizeof s);
    s.total = -1;
    s.clen = -1;
    stream_setup(&s, &fi);
    buf_t b = {0};
    CURL *c = curl_easy_init();
    if (!c) return;
    snprintf(range, sizeof range, "0-%d", PRE_BYTES - 1);
    curl_easy_setopt(c, CURLOPT_SHARE, g_share);
    curl_easy_setopt(c, CURLOPT_URL, fi.url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, USER_AGENT);
    if (CORE_COOKIES) curl_easy_setopt(c, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_RANGE, range);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, cb_hdr);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &s);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb_pre);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_perform(c);
    curl_easy_cleanup(c);
    if (s.status == 200 && s.total < 0) s.total = s.clen;
    unsigned char *plain = NULL;
    if ((s.status == 200 || s.status == 206) && s.total > 0 && b.n &&
        (b.n == PRE_BYTES || (long long)b.n == s.total) && (plain = malloc(b.n + 32))) {
        int ol = 0;
        if (!s.enc) memcpy(plain, b.p, b.n);
        else if (ctr_init(&s, 0) || !EVP_DecryptUpdate(s.ctx, plain, &ol, (unsigned char *)b.p, (int)b.n) ||
                 ol != (int)b.n) { free(plain); plain = NULL; }
    }
    if (s.ctx) EVP_CIPHER_CTX_free(s.ctx);
    if (plain) {
        pthread_mutex_lock(&g_lock);
        size_t k = 0;
        for (size_t i = 0; i < sizeof g_pre / sizeof g_pre[0]; i++) {
            if (!strcmp(g_pre[i].tid, tid) || !g_pre[i].data) { k = i; break; }
            if (g_pre[i].t < g_pre[k].t) k = i;
        }
        free(g_pre[k].data);
        snprintf(g_pre[k].tid, sizeof g_pre[k].tid, "%s", tid);
        snprintf(g_pre[k].quality, sizeof g_pre[k].quality, "%s", q);
        snprintf(g_pre[k].codec, sizeof g_pre[k].codec, "%s", fi.codec);
        g_pre[k].data = plain;
        g_pre[k].len = b.n;
        g_pre[k].total = s.total;
        g_pre[k].t = time(NULL);
        pthread_mutex_unlock(&g_lock);
        logm(1, "трек %s: начало в памяти (%zu Б из %lld)", tid, b.n, s.total);
    }
    free(b.p);
}

/* ---------- файл трека для декодера ---------- */
/* Окно файла в памяти (кольцо SRC_CAP), его докачивает свой поток; начало из g_pre — сразу,
 * без сети. Чтение с места rpos; место далеко от окна (перемотка) — новый запрос к CDN
 * оттуда. Обрыв со стороны CDN или протухшая ссылка — новая ссылка и докачка с того же места */
#define SRC_CAP   (4 * 1024 * 1024)
#define SRC_BACK  (512 * 1024)                       /* прочитанное, что держим для перемотки назад */
#define SRC_AHEAD (512 * 1024)                       /* перемотка вперёд ближе — дождаться, без запроса */

static volatile unsigned g_gen;                      /* меняет команда плееру (другой трек, стоп) */
static void (*g_src_idle)(void);                     /* пока ждём данных: тишина в ALSA (поток плеера) */

typedef struct {
    char tid[32];
    unsigned gen;                                    /* g_gen при открытии: сменился — читать нечего */
    pthread_mutex_t mx;
    pthread_cond_t cv;
    unsigned char *buf;                              /* байт файла x — в buf[x % SRC_CAP] */
    long long lo, hi, rpos, total;                   /* в памяти [lo, hi), читаем с rpos; total < 0 — неизвестен */
    int restart, closing, done, failed, refs;
    stream_t s;
} src_t;

static void cond_init(pthread_cond_t *c)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
}

static void cond_wait_ms(pthread_cond_t *c, pthread_mutex_t *m, int ms)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait(c, m, &t);
}

static void src_unref(src_t *s)
{
    pthread_mutex_lock(&s->mx);
    int last = --s->refs == 0;
    pthread_mutex_unlock(&s->mx);
    if (!last) return;
    if (s->s.ctx) EVP_CIPHER_CTX_free(s->s.ctx);
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mx);
    free(s->buf);
    free(s);
}

/* расшифрованное — в кольцо; -1 — бросить запрос (перемотка, закрытие) */
static int src_put(src_t *s, const unsigned char *d, size_t n)
{
    pthread_mutex_lock(&s->mx);
    while (n) {
        if (s->restart || s->closing) { pthread_mutex_unlock(&s->mx); return -1; }
        long long room = SRC_CAP - (s->hi - s->lo);
        if (!room) {
            long long keep = s->rpos - SRC_BACK;        /* давно прочитанное — освободить */
            if (keep > s->hi) keep = s->hi;
            if (keep > s->lo) s->lo = keep;
            else cond_wait_ms(&s->cv, &s->mx, 200);   /* полно: ждать читателя */
            continue;
        }
        size_t k = n < (size_t)room ? n : (size_t)room, at = (size_t)(s->hi % SRC_CAP);
        size_t first = SRC_CAP - at < k ? SRC_CAP - at : k;
        memcpy(s->buf + at, d, first);
        memcpy(s->buf, d + first, k - first);
        s->hi += (long long)k;
        d += k;
        n -= k;
        pthread_cond_broadcast(&s->cv);
    }
    pthread_mutex_unlock(&s->mx);
    return 0;
}

static size_t cb_src(char *d, size_t sz, size_t n, void *u)
{
    src_t *src = u;
    stream_t *s = &src->s;
    size_t len = sz * n;
    if (s->status != 200 && s->status != 206) { s->failed = 1; return 0; }
    if (!s->fetch_started) {
        /* откуда на самом деле начались данные: 206 — из Content-Range, 200 — с нуля */
        s->fetch_started = 1;
        if (s->status == 200 && s->clen >= 0) s->total = s->clen;
        long long actual = s->status == 206 ? s->cr_start : 0;
        if (actual != s->fetch_from) {
            if (actual > s->fetch_from || ctr_init(s, actual)) { s->failed = 1; return 0; }
            s->skip = s->fetch_from - actual;
        }
        if (s->total > 0) {
            pthread_mutex_lock(&src->mx);
            src->total = s->total;
            pthread_mutex_unlock(&src->mx);
        }
    }
    unsigned char out[65536 + 32];
    size_t off = 0;
    while (off < len) {
        size_t in = len - off > 65536 ? 65536 : len - off, chunk = in;
        const unsigned char *p = (unsigned char *)d + off;
        if (s->enc) {
            int ol = 0;
            if (!EVP_DecryptUpdate(s->ctx, out, &ol, p, (int)chunk)) { s->failed = 1; return 0; }
            p = out; chunk = (size_t)ol;
        }
        if (s->skip > 0) {
            size_t d0 = s->skip > (long long)chunk ? chunk : (size_t)s->skip;
            s->skip -= (long long)d0; p += d0; chunk -= d0;
        }
        if (chunk && src_put(src, p, chunk)) return 0;
        off += in;
    }
    return len;
}

static int cb_src_prog(void *u, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un)
{
    src_t *s = u;
    (void)dt; (void)dn; (void)ut; (void)un;
    return s->restart || s->closing;                 /* перемотка или файл закрыт — бросить запрос */
}

/* один запрос к CDN с from: 0 — ответ дочитан, 1 — брошен (перемотка, закрытие), -1 — ошибка */
static int src_fetch(src_t *src, const finfo_t *fi, long long from)
{
    stream_t *s = &src->s;
    CURL *c = curl_easy_init();
    if (!c) return -1;
    char range[48];
    s->status = 0; s->clen = -1; s->cr_start = 0; s->failed = 0;
    s->fetch_from = from; s->fetch_started = 0; s->skip = 0;
    curl_easy_setopt(c, CURLOPT_SHARE, g_share);
    curl_easy_setopt(c, CURLOPT_URL, fi->url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, USER_AGENT);
    if (CORE_COOKIES) curl_easy_setopt(c, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, cb_hdr);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, s);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb_src);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, src);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, cb_src_prog);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, src);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);  /* 30 с без данных — докачка новым запросом */
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 65536L);
    if (from > 0) {
        snprintf(range, sizeof range, "%lld-", from);
        curl_easy_setopt(c, CURLOPT_RANGE, range);
    }
    CURLcode rc = curl_easy_perform(c);
    long code = 0, nc = 0, redir = 0;
    double tls = 0, ttfb = 0;
    char *eff = NULL;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(c, CURLINFO_NUM_CONNECTS, &nc);
    curl_easy_getinfo(c, CURLINFO_REDIRECT_COUNT, &redir);
    curl_easy_getinfo(c, CURLINFO_APPCONNECT_TIME, &tls);
    curl_easy_getinfo(c, CURLINFO_STARTTRANSFER_TIME, &ttfb);
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    if (g_verbose) {
        char host[128] = "";
        const char *h = eff ? strstr(eff, "://") : NULL;
        if (h) snprintf(host, sizeof host, "%.*s", (int)strcspn(h + 3, "/"), h + 3);
        logm(1, "CDN %s с %lld: соединений %ld, редиректов %ld, TLS %.3f, первый байт %.3f с",
             host, from, nc, redir, tls, ttfb);
    }
    curl_easy_cleanup(c);
    if (rc == CURLE_OK) return 0;
    if (src->restart || src->closing) return 1;
    logm(0, "трек %s: CDN %s (curl %d, HTTP %ld, с %lld)", src->tid, curl_easy_strerror(rc), (int)rc, code, from);
    return -1;
}

static void *src_thread(void *arg)
{
    src_t *src = arg;
    finfo_t fi;
    char err[300];
    int fails = 0, have_fi = 0;
    pthread_mutex_lock(&src->mx);
    for (;;) {
        while (!src->closing && !src->restart && (src->done || src->failed))
            pthread_cond_wait(&src->cv, &src->mx);
        if (src->closing) break;
        if (src->restart) {                          /* читатель уже поставил lo = hi = rpos */
            src->restart = src->done = src->failed = 0;
            fails = 0;
        }
        long long from = src->hi;
        if (src->total >= 0 && from >= src->total) { src->done = 1; continue; }
        pthread_mutex_unlock(&src->mx);

        int r = -1;
        if (fails) { cache_expire(src->tid); have_fi = 0; } /* ссылка могла протухнуть — новая */
        if (!have_fi && file_info(src->tid, &fi, err, sizeof err)) {
            logm(0, "трек %s: %s", src->tid, err);
        } else {
            have_fi = 1;
            stream_setup(&src->s, &fi);
            r = ctr_init(&src->s, from) ? -1 : src_fetch(src, &fi, from);
        }

        pthread_mutex_lock(&src->mx);
        if (src->closing || src->restart) continue;
        if (src->total >= 0 ? src->hi >= src->total : r == 0) {
            if (src->total < 0) src->total = src->hi;
            src->done = 1;
        } else {
            if (src->hi > from) fails = 0;
            if (++fails > 5) {                       /* ~15 с: начало из памяти ещё играет */
                logm(0, "трек %s: CDN не отдаёт файл", src->tid);
                src->failed = 1;
            } else {
                logm(0, "трек %s: докачка с %lld", src->tid, src->hi);
                struct timespec t0, t;               /* пауза, но закрытие и перемотка — сразу */
                clock_gettime(CLOCK_MONOTONIC, &t0);
                int ms = 0;
                while (!src->closing && !src->restart && ms < 1000 * fails) {
                    cond_wait_ms(&src->cv, &src->mx, 1000 * fails - ms);
                    clock_gettime(CLOCK_MONOTONIC, &t);
                    ms = (int)((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000);
                }
            }
        }
        pthread_cond_broadcast(&src->cv);
    }
    pthread_mutex_unlock(&src->mx);
    src_unref(src);
    return NULL;
}

static src_t *src_open(const char *tid, unsigned gen)
{
    src_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    if (!(s->buf = malloc(SRC_CAP))) { free(s); return NULL; }
    snprintf(s->tid, sizeof s->tid, "%s", tid);
    s->gen = gen;
    s->total = s->s.total = s->s.clen = -1;
    s->refs = 2;                                     /* читатель и поток докачки */
    pthread_mutex_init(&s->mx, NULL);
    cond_init(&s->cv);
    pre_t pre;
    if (pre_take(tid, &pre)) {
        size_t k = pre.len < SRC_CAP ? pre.len : SRC_CAP;
        memcpy(s->buf, pre.data, k);
        s->hi = (long long)k;
        s->total = s->s.total = pre.total;
        free(pre.data);
        logm(1, "трек %s: начало из памяти", tid);
    }
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 512 * 1024);
    if (pthread_create(&th, &at, src_thread, s)) { s->refs = 1; s->failed = 1; }
    pthread_attr_destroy(&at);
    return s;
}

/* поток докачки заканчивается сам, когда бросит запрос */
static void src_close(src_t *s)
{
    if (!s) return;
    pthread_mutex_lock(&s->mx);
    s->closing = 1;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mx);
    src_unref(s);
}

/* до n байт с места чтения: сколько прочитано, 0 — конец файла, -1 — файл не идёт или команда плееру */
static long src_read(src_t *s, void *out, size_t n)
{
    long r = -1;
    pthread_mutex_lock(&s->mx);
    while (g_gen == s->gen) {
        if (s->rpos < s->lo || s->rpos > s->hi + SRC_AHEAD) {   /* перемотка мимо окна */
            s->lo = s->hi = s->rpos;
            s->restart = 1;
            pthread_cond_broadcast(&s->cv);
        }
        if (s->rpos < s->hi) {
            size_t k = (size_t)(s->hi - s->rpos) < n ? (size_t)(s->hi - s->rpos) : n;
            size_t at = (size_t)(s->rpos % SRC_CAP), first = SRC_CAP - at < k ? SRC_CAP - at : k;
            memcpy(out, s->buf + at, first);
            memcpy((unsigned char *)out + first, s->buf, k - first);
            s->rpos += (long long)k;
            pthread_cond_broadcast(&s->cv);
            r = (long)k;
            break;
        }
        if (s->total >= 0 && s->rpos >= s->total) { r = 0; break; }
        if (s->failed) break;
        if (g_src_idle) {
            pthread_mutex_unlock(&s->mx);
            g_src_idle();
            pthread_mutex_lock(&s->mx);
        }
        cond_wait_ms(&s->cv, &s->mx, 50);
    }
    pthread_mutex_unlock(&s->mx);
    return r;
}

static long src_read_full(src_t *s, void *out, size_t n)
{
    size_t got = 0;
    while (got < n) {
        long r = src_read(s, (unsigned char *)out + got, n - got);
        if (r < 0) return -1;
        if (!r) break;
        got += (size_t)r;
    }
    return (long)got;
}

static void src_seek(src_t *s, long long pos)
{
    pthread_mutex_lock(&s->mx);
    s->rpos = pos < 0 ? 0 : pos;
    pthread_cond_broadcast(&s->cv);                  /* докачка ждёт места в кольце — оно могло появиться */
    pthread_mutex_unlock(&s->mx);
}

static long long src_tell(src_t *s)
{
    pthread_mutex_lock(&s->mx);
    long long r = s->rpos;
    pthread_mutex_unlock(&s->mx);
    return r;
}

static long long src_len(src_t *s)
{
    pthread_mutex_lock(&s->mx);
    long long r = s->total;
    pthread_mutex_unlock(&s->mx);
    return r;
}

/* ---------- декодеры: FLAC (libFLAC), MP3 (libmad) — в int32, каналы чередуются ---------- */
#define MP3_IN 32768

/* FLAC в MP4 (flac-mp4): сэмплы дорожки — целые кадры FLAC. libFLAC читает поток
 * «fLaC + STREAMINFO из dfLa» и за ним содержимое mdat подряд. Сплошной файл (один mdat) —
 * поток линеен, перемотку делает libFLAC; фрагментированный (moof+mdat…) — перемотка своя:
 * фрагмент по sidx или поиском moof с его tfdt, лишнее до места отбрасывает fl_write */
typedef struct {
    unsigned char hdr[42];                           /* fLaC + STREAMINFO */
    long long vpos;                                  /* место в потоке libFLAC */
    int frag;
    long long m0, mlen;                              /* сплошной: mdat [m0, m0 + mlen) */
    long long fpos, x1, frag0;                       /* фрагм.: читаем с fpos до x1 (конец mdat), первый moof */
    uint32_t ts;                                     /* timescale дорожки */
    double mdur;                                     /* длительность по боксам, с */
    int sx_n;                                        /* sidx: начала фрагментов в файле и их время, с */
    long long *sx_off;
    double *sx_t;
} mp4_t;

typedef struct {
    src_t *src;
    int flac, mp4;
    mp4_t m4;
    long long skip_to;                               /* после своей перемотки: сэмпл, с которого отдавать; -1 — нет */
    unsigned rate, ch, bits;                         /* bits — значащих в сэмпле int32 */
    double dur;                                      /* с, 0 — неизвестна */
    int kbps;
    int32_t *pcm;                                    /* декодированное */
    size_t pn, pcap;                                 /* кадров в pcm; вместимость, кадров */
    int held;                                        /* pcm от перемотки FLAC — отдать до декодирования */
    FLAC__StreamDecoder *fl;
    FLAC__uint64 samples;
    struct mad_stream ms;
    struct mad_frame mf;
    struct mad_synth sy;
    int mad, first, eof;                             /* first — первый кадр разобран, ещё не сыгран */
    unsigned char *in;
    long long data0;                                 /* начало кадров (после ID3v2) */
    unsigned long xframes;                           /* кадров по заголовку Xing, 0 — нет */
    unsigned char toc[100];
    int toc_ok;
    long long drop, left, total_out;                 /* сэмплов: выбросить в начале; осталось выдать (-1 — не считать) */
} dec_t;

static int pcm_room(dec_t *d, size_t frames)
{
    if (d->pn + frames <= d->pcap) return 0;
    size_t c = d->pcap ? d->pcap : 4096;
    while (c < d->pn + frames) c *= 2;
    int32_t *p = realloc(d->pcm, c * d->ch * sizeof *p);
    if (!p) return -1;
    d->pcm = p;
    d->pcap = c;
    return 0;
}

/* ---------- MP4: боксы ---------- */
static uint32_t be32(const unsigned char *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint64_t be64(const unsigned char *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

/* n байт файла с pos; 0 — прочитано */
static int rd_at(src_t *s, long long pos, void *b, size_t n)
{
    src_seek(s, pos);
    return src_read_full(s, b, n) == (long)n ? 0 : -1;
}

/* заголовок бокса в файле с pos: тип, полный размер (0 — до конца файла), длина заголовка */
static int box_at(src_t *s, long long pos, char type[5], long long *size, int *hl)
{
    unsigned char h[16];
    if (rd_at(s, pos, h, 8)) return -1;
    memcpy(type, h + 4, 4);
    type[4] = 0;
    *size = be32(h);
    *hl = 8;
    if (*size == 1) {
        if (rd_at(s, pos + 8, h + 8, 8)) return -1;
        *size = (long long)be64(h + 8);
        *hl = 16;
    }
    if (*size == 0) {
        long long t = src_len(s);
        *size = t > pos ? t - pos : 0;
    }
    return *size >= *hl ? 0 : -1;
}

/* бокс в памяти по пути "trak/mdia/mdhd" среди [p, p + n): содержимое и его длина, NULL — нет */
static const unsigned char *box_find(const unsigned char *p, size_t n, const char *path, size_t *len)
{
    while (*path) {
        size_t pl = strcspn(path, "/");
        const unsigned char *hit = NULL;
        size_t hn = 0;
        while (n >= 8) {
            uint64_t sz = be32(p);
            size_t hl = 8;
            if (sz == 1) { if (n < 16) return NULL; sz = be64(p + 8); hl = 16; }
            else if (sz == 0) sz = n;
            if (sz < hl || sz > n) return NULL;
            if (pl == 4 && !memcmp(p + 4, path, 4)) { hit = p + hl; hn = (size_t)sz - hl; break; }
            p += sz;
            n -= (size_t)sz;
        }
        if (!hit) return NULL;
        p = hit;
        n = hn;
        path += pl;
        if (*path == '/') path++;
    }
    *len = n;
    return p;
}

/* бокс целиком в память (не больше max) */
static unsigned char *box_load(src_t *s, long long pos, long long size, long long max)
{
    if (size > max) return NULL;
    unsigned char *b = malloc((size_t)size);
    if (b && rd_at(s, pos, b, (size_t)size)) { free(b); b = NULL; }
    return b;
}

/* время фрагмента (tfdt в moof с at), с; < 0 — нет */
static double moof_time(dec_t *d, long long at)
{
    char ty[5];
    long long sz;
    int hl;
    if (box_at(d->src, at, ty, &sz, &hl) || strcmp(ty, "moof")) return -1;
    unsigned char *b = box_load(d->src, at, sz, 1 << 20);
    if (!b) return -1;
    size_t n;
    const unsigned char *p = box_find(b + hl, (size_t)(sz - hl), "traf/tfdt", &n);
    double t = -1;
    if (p && n >= 8 && d->m4.ts)
        t = (double)(p[0] == 1 && n >= 12 ? be64(p + 4) : be32(p + 4)) / d->m4.ts;
    free(b);
    return t;
}

/* первый moof не раньше from (ищем «moof….mfhd» в 2 МБ); -1 — нет */
static long long moof_find(dec_t *d, long long from)
{
    unsigned char b[65536 + 12];
    size_t keep = 0;
    long long base = from;
    while (base - from < 2 * 1024 * 1024) {
        src_seek(d->src, base + (long long)keep);
        long r = src_read_full(d->src, b + keep, sizeof b - keep);
        if (r <= 0) return -1;
        size_t n = keep + (size_t)r;
        for (size_t i = 4; i + 8 <= n; i++)
            if (!memcmp(b + i, "moof", 4) && !memcmp(b + i + 8, "mfhd", 4)) {
                uint32_t sz = be32(b + i - 4);
                if (sz >= 24 && sz < (1u << 24)) return base + (long long)i - 4;
            }
        if (n < sizeof b) return -1;                 /* конец файла */
        keep = 12;
        memmove(b, b + n - keep, keep);
        base += (long long)(n - keep);
    }
    return -1;
}

/* поток libFLAC из MP4: n байт в b; 0 — конец, -1 — ошибка */
static long m4_read(dec_t *d, unsigned char *b, size_t n)
{
    mp4_t *m = &d->m4;
    if (m->vpos < (long long)sizeof m->hdr) {
        size_t k = sizeof m->hdr - (size_t)m->vpos;
        if (k > n) k = n;
        memcpy(b, m->hdr + m->vpos, k);
        m->vpos += (long long)k;
        return (long)k;
    }
    long long at, end;
    if (!m->frag) {
        at = m->m0 + m->vpos - (long long)sizeof m->hdr;
        end = m->m0 + m->mlen;
    } else {
        while (m->fpos >= m->x1) {                   /* mdat кончился: боксы до следующего mdat */
            char ty[5];
            long long sz;
            int hl;
            long long t = src_len(d->src);
            if (t >= 0 && m->x1 >= t) return 0;
            if (box_at(d->src, m->x1, ty, &sz, &hl)) return t >= 0 ? -1 : 0;
            if (!strcmp(ty, "mdat")) m->fpos = m->x1 + hl;
            m->x1 += sz;
        }
        at = m->fpos;
        end = m->x1;
    }
    if (at >= end) return 0;
    if ((long long)n > end - at) n = (size_t)(end - at);
    src_seek(d->src, at);
    long r = src_read(d->src, b, n);
    if (r > 0) {
        m->vpos += r;
        m->fpos += r;
    }
    return r;
}

/* фрагментированный: перемотка на t с — к началу фрагмента до t, лишнее отбросит fl_write */
static int m4_seek(dec_t *d, double t)
{
    mp4_t *m = &d->m4;
    long long at = -1;
    if (m->sx_n) {
        at = m->sx_off[0];
        for (int i = 1; i < m->sx_n && m->sx_t[i] <= t; i++) at = m->sx_off[i];
    } else if (t < 0.5 || d->dur <= 0) {
        at = m->frag0;
    } else {                                         /* по размеру файла, уточняя по tfdt */
        long long size = src_len(d->src), span = size - m->frag0;
        if (span <= 0) return -1;
        double best = -1;                            /* лучший фрагмент: начался не позже t */
        at = m->frag0;
        long long pos = m->frag0 + (long long)(t / d->dur * (double)span);
        for (int it = 0; it < 8; it++) {
            if (pos < m->frag0) pos = m->frag0;
            long long a = moof_find(d, pos);
            double ft = a >= 0 ? moof_time(d, a) : -1;
            if (a >= 0 && ft < 0) {                  /* нет tfdt — время не проверить */
                if (best < 0) at = a;
                break;
            }
            if (a < 0) {                             /* за pos moof нет — ближе к найденному */
                pos = at + (pos - at) / 2;
                if (pos - at < 4096) break;
                continue;
            }
            if (ft <= t + 0.001) {
                if (ft > best) { best = ft; at = a; }
                if (t - ft < 15) break;              /* недалеко — доиграем вхолостую */
                long long np = a + (long long)((t - ft) / d->dur * (double)span * 0.9);
                pos = np > a ? np : a + 1;
            } else {
                if (a == m->frag0) { at = a; break; }
                pos -= (long long)((ft - t) / d->dur * (double)span) + 256 * 1024;
            }
        }
    }
    m->x1 = m->fpos = at;
    m->vpos = (long long)sizeof m->hdr;
    if (!FLAC__stream_decoder_flush(d->fl)) return -1;
    d->skip_to = (long long)(t * d->rate);
    return 0;
}

/* разбор MP4 до первого кадра; 0 — FLAC внутри, заголовок для libFLAC готов */
static int m4_open(dec_t *d, char *err, size_t esz)
{
    mp4_t *m = &d->m4;
    src_t *s = d->src;
    unsigned char *moov = NULL, *sidx = NULL;
    long long pos = 0, moov_n = 0, sidx_n = 0, sidx_end = 0, mvex_dur = 0, moof0 = -1;
    int moov_hl = 8, sidx_hl = 8, rc = -1;
    m->m0 = -1;
    for (int g = 0; g < 64; g++) {
        char ty[5];
        long long sz;
        int hl;
        long long t = src_len(s);
        if ((t >= 0 && pos >= t) || box_at(s, pos, ty, &sz, &hl)) break;
        if (!strcmp(ty, "moov") && !moov) {
            if (!(moov = box_load(s, pos, sz, 8 << 20))) break;
            moov_n = sz; moov_hl = hl;
        } else if (!strcmp(ty, "sidx") && !sidx) {
            sidx = box_load(s, pos, sz, 1 << 20);
            sidx_n = sz; sidx_hl = hl; sidx_end = pos + sz;
        } else if (!strcmp(ty, "moof")) {
            if (moof0 < 0) moof0 = pos;
        } else if (!strcmp(ty, "mdat") && m->m0 < 0 && moof0 < 0) {
            m->m0 = pos + hl; m->mlen = sz - hl;
        }
        if (moov && (moof0 >= 0 || m->m0 >= 0)) break;
        pos += sz;
    }
    if (!moov) { snprintf(err, esz, "MP4: нет moov"); goto out; }
    const unsigned char *mv = moov + moov_hl, *p;
    size_t mn = (size_t)(moov_n - moov_hl), n;
    if ((p = box_find(mv, mn, "trak/mdia/mdhd", &n)) && n >= 24) {
        int v1 = p[0] == 1 && n >= 32;
        m->ts = be32(p + (v1 ? 20 : 12));
        uint64_t du = v1 ? be64(p + 24) : be32(p + 16);
        if (m->ts && du && du != (v1 ? UINT64_MAX : 0xffffffffu)) m->mdur = (double)du / m->ts;
    }
    if (m->mdur <= 0 && (p = box_find(mv, mn, "mvex/mehd", &n)) && n >= 8)
        mvex_dur = (long long)(p[0] == 1 && n >= 12 ? be64(p + 4) : be32(p + 4));
    if (mvex_dur > 0 && (p = box_find(mv, mn, "mvhd", &n)) && n >= 20) {
        uint32_t mts = be32(p + (p[0] == 1 ? 20 : 12));
        if (mts) m->mdur = (double)mvex_dur / mts;
    }
    /* stsd: запись fLaC, в ней после 28 байт полей звука — dfLa */
    if (!(p = box_find(mv, mn, "trak/mdia/minf/stbl/stsd", &n)) || n < 16 + 28 || memcmp(p + 12, "fLaC", 4)) {
        snprintf(err, esz, "MP4: не FLAC");
        goto out;
    }
    size_t en = be32(p + 8);
    if (en < 8 + 28 || en > n - 8) { snprintf(err, esz, "MP4: stsd"); goto out; }
    const unsigned char *fl = box_find(p + 8 + 8 + 28, en - 8 - 28, "dfLa", &n);
    if (!fl || n < 4 + 4 + 34 || (fl[4] & 0x7f) != 0 || be32(fl + 4) != (0x22u | (uint32_t)fl[4] << 24)) {
        snprintf(err, esz, "MP4: нет STREAMINFO в dfLa");
        goto out;
    }
    memcpy(m->hdr, "fLaC", 4);
    memcpy(m->hdr + 4, fl + 4, 38);
    m->hdr[4] = 0x80;                                /* единственный блок метаданных */
    if (moof0 >= 0) {
        m->frag = 1;
        m->frag0 = m->x1 = m->fpos = moof0;
        if (sidx && sidx_n - sidx_hl >= 24) {
            const unsigned char *q = sidx + sidx_hl, *e = sidx + sidx_n;
            int v1 = q[0] == 1;
            uint32_t sts = be32(q + 8);
            uint64_t ept = v1 ? be64(q + 12) : be32(q + 12), fo = v1 ? be64(q + 20) : be32(q + 16);
            q += v1 ? 28 : 20;
            unsigned cnt = (unsigned)(q[2] << 8 | q[3]);
            q += 4;
            if (sts && cnt && q + 12 * (size_t)cnt <= e &&
                (m->sx_off = malloc(cnt * sizeof *m->sx_off)) && (m->sx_t = malloc(cnt * sizeof *m->sx_t))) {
                long long o = sidx_end + (long long)fo;
                uint64_t tt = ept;
                for (unsigned i = 0; i < cnt; i++, q += 12) {
                    if (q[0] & 0x80) { m->sx_n = 0; break; }   /* ссылка на другой sidx — не разбираем */
                    m->sx_off[m->sx_n] = o;
                    m->sx_t[m->sx_n++] = (double)tt / sts;
                    o += be32(q) & 0x7fffffff;
                    tt += be32(q + 4);
                }
                if (m->sx_n > 1 && m->mdur <= 0) m->mdur = (double)(tt - ept) / sts;
                if (m->sx_n < 2) m->sx_n = 0;        /* sidx на один фрагмент (DASH) — искать по moof */
            }
        }
    } else if (m->m0 >= 0) {
        if (m->mlen <= 0) { snprintf(err, esz, "MP4: пустой mdat"); goto out; }
    } else {
        snprintf(err, esz, "MP4: нет данных");
        goto out;
    }
    d->mp4 = 1;
    rc = 0;
out:
    free(moov);
    free(sidx);
    return rc;
}

static FLAC__StreamDecoderReadStatus fl_read(const FLAC__StreamDecoder *f, FLAC__byte b[], size_t *n, void *u)
{
    dec_t *d = u;
    (void)f;
    long r = d->mp4 ? m4_read(d, b, *n) : src_read(d->src, b, *n);
    *n = r > 0 ? (size_t)r : 0;
    return r < 0 ? FLAC__STREAM_DECODER_READ_STATUS_ABORT
         : r ? FLAC__STREAM_DECODER_READ_STATUS_CONTINUE : FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
}

static FLAC__StreamDecoderSeekStatus fl_seek(const FLAC__StreamDecoder *f, FLAC__uint64 off, void *u)
{
    dec_t *d = u;
    (void)f;
    if (d->mp4) {
        if (d->m4.frag) return FLAC__STREAM_DECODER_SEEK_STATUS_UNSUPPORTED;
        d->m4.vpos = (long long)off;
    } else {
        src_seek(d->src, (long long)off);
    }
    return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
}

static FLAC__StreamDecoderTellStatus fl_tell(const FLAC__StreamDecoder *f, FLAC__uint64 *off, void *u)
{
    dec_t *d = u;
    (void)f;
    if (d->mp4) {
        if (d->m4.frag) return FLAC__STREAM_DECODER_TELL_STATUS_UNSUPPORTED;
        *off = (FLAC__uint64)d->m4.vpos;
    } else {
        *off = (FLAC__uint64)src_tell(d->src);
    }
    return FLAC__STREAM_DECODER_TELL_STATUS_OK;
}

static FLAC__StreamDecoderLengthStatus fl_len(const FLAC__StreamDecoder *f, FLAC__uint64 *len, void *u)
{
    dec_t *d = u;
    (void)f;
    long long t = d->mp4 ? (d->m4.frag ? -1 : (long long)sizeof d->m4.hdr + d->m4.mlen) : src_len(d->src);
    if (t < 0) return FLAC__STREAM_DECODER_LENGTH_STATUS_UNSUPPORTED;
    *len = (FLAC__uint64)t;
    return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
}

static FLAC__bool fl_eof(const FLAC__StreamDecoder *f, void *u)
{
    dec_t *d = u;
    (void)f;
    if (d->mp4) return !d->m4.frag && d->m4.vpos >= (long long)sizeof d->m4.hdr + d->m4.mlen;
    long long t = src_len(d->src);
    return t >= 0 && src_tell(d->src) >= t;
}

static FLAC__StreamDecoderWriteStatus fl_write(const FLAC__StreamDecoder *f, const FLAC__Frame *fr,
                                              const FLAC__int32 *const buf[], void *u)
{
    dec_t *d = u;
    (void)f;
    unsigned n = fr->header.blocksize, i = 0;
    if (fr->header.channels != d->ch || fr->header.bits_per_sample != d->bits)
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    if (d->skip_to >= 0) {                           /* своя перемотка: кадры до места — мимо */
        long long first = fr->header.number_type == FLAC__FRAME_NUMBER_TYPE_SAMPLE_NUMBER
                        ? (long long)fr->header.number.sample_number
                        : (long long)fr->header.number.frame_number * n;
        if (first + n <= d->skip_to) return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
        if (d->skip_to > first) i = (unsigned)(d->skip_to - first);
        d->skip_to = -1;
    }
    if (pcm_room(d, n - i)) return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    int32_t *o = d->pcm + d->pn * d->ch;
    for (; i < n; i++)
        for (unsigned c = 0; c < d->ch; c++) *o++ = buf[c][i];
    d->pn = (size_t)(o - d->pcm) / d->ch;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

static void fl_meta(const FLAC__StreamDecoder *f, const FLAC__StreamMetadata *m, void *u)
{
    dec_t *d = u;
    (void)f;
    if (m->type != FLAC__METADATA_TYPE_STREAMINFO) return;
    d->rate = m->data.stream_info.sample_rate;
    d->ch = m->data.stream_info.channels;
    d->bits = m->data.stream_info.bits_per_sample;
    d->samples = m->data.stream_info.total_samples;
}

static void fl_error(const FLAC__StreamDecoder *f, FLAC__StreamDecoderErrorStatus st, void *u)
{
    (void)f; (void)u;
    logm(1, "FLAC: %s", FLAC__StreamDecoderErrorStatusString[st]);
}

/* как MPD: округлить, обрезать, 24 бита */
static int32_t mad24(mad_fixed_t s)
{
    s += 1L << (MAD_F_FRACBITS - 24);
    if (s >= MAD_F_ONE) s = MAD_F_ONE - 1;
    else if (s < -MAD_F_ONE) s = -MAD_F_ONE;
    return s >> (MAD_F_FRACBITS + 1 - 24);
}

/* ещё данных для libmad: недоразобранное — в начало буфера, дочитать; 0 — конец уже отдан, -1 — ошибка */
static int mp3_fill(dec_t *d)
{
    if (d->eof) return 0;
    size_t keep = 0;
    if (d->ms.next_frame) {
        keep = (size_t)(d->ms.bufend - d->ms.next_frame);
        if (keep >= MP3_IN) keep = 0;                /* мусор без кадров — мимо */
        memmove(d->in, d->ms.next_frame, keep);
    }
    long r = src_read(d->src, d->in + keep, MP3_IN - keep);
    if (r < 0) return -1;
    if (!r) {                                        /* конец: libmad нужны нули за последним кадром */
        memset(d->in + keep, 0, MAD_BUFFER_GUARD);
        keep += MAD_BUFFER_GUARD;
        d->eof = 1;
    } else {
        keep += (size_t)r;
    }
    mad_stream_buffer(&d->ms, d->in, keep);
    d->ms.error = MAD_ERROR_NONE;
    return 1;
}

/* следующий кадр в d->mf: 1, конец файла — 0, ошибка — -1 */
static int mp3_frame(dec_t *d)
{
    for (;;) {
        if (!d->ms.buffer || d->ms.error == MAD_ERROR_BUFLEN) {
            int r = mp3_fill(d);
            if (r <= 0) return r;
        }
        if (!mad_frame_decode(&d->mf, &d->ms)) return 1;
        if (d->ms.error != MAD_ERROR_BUFLEN && !MAD_RECOVERABLE(d->ms.error)) return -1;
    }
}

/* заголовок Xing/Info в первом кадре (разбор как в MPD): кадров, оглавление; через 120 байт
 * от его начала — тег LAME с задержкой и добивкой кодера. 1 — кадр служебный, без звука */
static int mp3_xing(dec_t *d, unsigned spf)
{
    struct mad_bitptr p = d->ms.anc_ptr;
    int bl = (int)d->ms.anc_bitlen, bl0 = bl;
    if (bl < 16) return 0;
    unsigned long b = mad_bit_read(&p, 16);
    bl -= 16;
    if (b == ('X' << 8 | 'i') || b == ('I' << 8 | 'n')) {
        if (bl < 16 || mad_bit_read(&p, 16) != (b == ('X' << 8 | 'i') ? ('n' << 8 | 'g') : ('f' << 8 | 'o'))) return 0;
        bl -= 16;
    } else if (b != ('n' << 8 | 'g') && b != ('f' << 8 | 'o')) {
        return 0;
    }
    if (bl < 32) return 0;
    unsigned long fl = mad_bit_read(&p, 32);
    bl -= 32;
    if (fl & 1) { if (bl < 32) return 0; d->xframes = mad_bit_read(&p, 32); bl -= 32; }
    if (fl & 2) { if (bl < 32) return 0; mad_bit_skip(&p, 32); bl -= 32; }
    if (fl & 4) {
        if (bl < 800) return 0;
        for (int i = 0; i < 100; i++) d->toc[i] = (unsigned char)mad_bit_read(&p, 8);
        d->toc_ok = 1;
        bl -= 800;
    }
    if (fl & 8) { if (bl < 32) return 0; mad_bit_skip(&p, 32); bl -= 32; }
    int rest = 960 - (bl0 - bl);
    if (rest < 0) return 1;
    mad_bit_skip(&p, (unsigned)rest);
    bl -= rest;
    if (bl < 288 || !d->xframes) return 1;
    char enc[10];
    unsigned ma, mi;
    for (int i = 0; i < 9; i++) enc[i] = (char)mad_bit_read(&p, 8);
    enc[9] = 0;
    if (strncmp(enc, "LAME", 4) || sscanf(enc + 4, "%u.%u", &ma, &mi) != 2) return 1;
    mad_bit_skip(&p, 16 + 32 + 16 + 16 + 16);       /* версия тега, пик, усиления, флаги */
    unsigned delay = mad_bit_read(&p, 12), pad = mad_bit_read(&p, 12);
    /* libmad добавляет 529 сэмплов тишины в начало и убирает столько же в конце */
    d->drop = delay + 529;
    d->total_out = (long long)d->xframes * spf - d->drop - (pad > 529 ? pad - 529 : 0);
    if (d->total_out < 0) d->total_out = 0;
    d->left = d->total_out;
    return 1;
}

static int dec_open_mp3(dec_t *d, char *err, size_t esz)
{
    unsigned char h[10];
    if (!(d->in = malloc(MP3_IN + MAD_BUFFER_GUARD))) return -1;
    mad_stream_init(&d->ms);
    mad_frame_init(&d->mf);
    mad_synth_init(&d->sy);
    d->mad = 1;
    d->left = d->total_out = -1;
    if (src_read_full(d->src, h, sizeof h) == (long)sizeof h && !memcmp(h, "ID3", 3))   /* ID3v2 — мимо */
        d->data0 = 10 + ((h[6] & 0x7f) << 21 | (h[7] & 0x7f) << 14 | (h[8] & 0x7f) << 7 | (h[9] & 0x7f))
                 + (h[5] & 0x10 ? 10 : 0);
    src_seek(d->src, d->data0);
    if (mp3_frame(d) <= 0) { snprintf(err, esz, "MP3: нет кадров"); return -1; }
    d->rate = d->mf.header.samplerate;
    d->ch = MAD_NCHANNELS(&d->mf.header);
    d->bits = 24;
    d->kbps = (int)(d->mf.header.bitrate / 1000);
    unsigned spf = 32 * MAD_NSBSAMPLES(&d->mf.header);
    long long size = src_len(d->src);
    if (mp3_xing(d, spf)) {
        if (d->xframes) d->dur = (double)d->xframes * spf / d->rate;
        if (d->dur > 0 && size > d->data0) d->kbps = (int)((size - d->data0) * 8 / d->dur / 1000);
    } else {
        d->first = 1;                                /* обычный кадр — сыграть и его */
        if (d->kbps && size > d->data0) d->dur = (double)(size - d->data0) * 8 / (d->kbps * 1000.0);
    }
    return 0;
}

/* формат по первым байтам: fLaC — FLAC, ftyp — FLAC в MP4, иначе MP3 */
static int dec_open(dec_t *d, char *err, size_t esz)
{
    unsigned char m[8];
    d->skip_to = -1;
    long r = src_read_full(d->src, m, sizeof m);
    if (r < (long)sizeof m) { snprintf(err, esz, r < 0 ? "файл не идёт" : "файл пустой"); return -1; }
    src_seek(d->src, 0);
    d->flac = !memcmp(m, "fLaC", 4);
    if (!memcmp(m + 4, "ftyp", 4)) {
        if (m4_open(d, err, esz)) return -1;
        d->flac = 1;
    }
    if (!d->flac) return dec_open_mp3(d, err, esz);
    if (!(d->fl = FLAC__stream_decoder_new()) ||
        FLAC__stream_decoder_init_stream(d->fl, fl_read, fl_seek, fl_tell, fl_len, fl_eof, fl_write, fl_meta,
                                         fl_error, d) != FLAC__STREAM_DECODER_INIT_STATUS_OK ||
        !FLAC__stream_decoder_process_until_end_of_metadata(d->fl) || !d->rate || !d->ch || d->bits < 4) {
        snprintf(err, esz, "FLAC не читается");
        return -1;
    }
    if (d->samples) d->dur = (double)d->samples / d->rate;
    else if (d->mp4) d->dur = d->m4.mdur;
    long long size = d->mp4 && !d->m4.frag ? d->m4.mlen : src_len(d->src);
    if (size > 0 && d->dur > 0) d->kbps = (int)(size * 8 / d->dur / 1000);
    if (d->mp4)
        logm(1, "FLAC в MP4%s: %u Гц, %u бит, %u кан., %.1f с%s", d->m4.frag ? " (фрагменты)" : "",
             d->rate, d->bits, d->ch, d->dur, d->m4.sx_n ? ", sidx" : "");
    return 0;
}

/* следующая порция в d->pcm: кадров (d->pn), 0 — конец, -1 — ошибка или команда плееру */
static long dec_read(dec_t *d)
{
    if (d->held) { d->held = 0; return (long)d->pn; }
    d->pn = 0;
    if (d->flac) {
        while (!d->pn) {
            if (FLAC__stream_decoder_get_state(d->fl) == FLAC__STREAM_DECODER_END_OF_STREAM) return 0;
            if (!FLAC__stream_decoder_process_single(d->fl)) return -1;
        }
        return (long)d->pn;
    }
    for (;;) {
        if (d->first) d->first = 0;
        else {
            int r = mp3_frame(d);
            if (r <= 0) return r;
        }
        mad_synth_frame(&d->sy, &d->mf);
        size_t n = d->sy.pcm.length, i = 0;
        if (d->drop > 0) {
            i = d->drop < (long long)n ? (size_t)d->drop : n;
            d->drop -= (long long)i;
        }
        if (d->left >= 0) {
            if ((long long)(n - i) > d->left) n = i + (size_t)d->left;
            d->left -= (long long)(n - i);
        }
        if (i >= n) {
            if (!d->left) return 0;
            continue;
        }
        if (pcm_room(d, n - i)) return -1;
        int32_t *o = d->pcm;
        unsigned sc = d->sy.pcm.channels;
        for (size_t j = i; j < n; j++)
            for (unsigned c = 0; c < d->ch; c++) *o++ = mad24(d->sy.pcm.samples[c < sc ? c : 0][j]);
        d->pn = n - i;
        return (long)d->pn;
    }
}

/* перемотка на t с от начала; 0 — получилось */
static int dec_seek(dec_t *d, double t)
{
    d->pn = 0;
    d->held = 0;
    if (t < 0) t = 0;
    if (d->mp4 && d->m4.frag) {
        if (d->dur > 0 && t >= d->dur) t = d->dur > 1 ? d->dur - 1 : 0;
        return m4_seek(d, t);
    }
    if (d->flac) {
        FLAC__uint64 s = (FLAC__uint64)(t * d->rate);
        if (d->samples && s >= d->samples) s = d->samples - 1;
        if (FLAC__stream_decoder_seek_absolute(d->fl, s)) { d->held = d->pn > 0; return 0; }
        if (FLAC__stream_decoder_get_state(d->fl) == FLAC__STREAM_DECODER_SEEK_ERROR) FLAC__stream_decoder_flush(d->fl);
        d->pn = 0;
        return -1;
    }
    long long size = src_len(d->src), pos;
    if (d->dur <= 0 || size <= d->data0) return -1;
    double f = t / d->dur > 1 ? 1 : t / d->dur;
    if (d->toc_ok) {                                 /* VBR: оглавление Xing */
        double pc = f * 100;
        int a = pc > 99 ? 99 : (int)pc;
        double fa = d->toc[a], fb = a < 99 ? d->toc[a + 1] : 256;
        pos = d->data0 + (long long)((fa + (fb - fa) * (pc - a)) / 256 * (double)(size - d->data0));
    } else {
        pos = d->data0 + (long long)(f * (double)(size - d->data0));
    }
    src_seek(d->src, pos);
    mad_stream_finish(&d->ms);
    mad_stream_init(&d->ms);
    mad_frame_mute(&d->mf);
    mad_synth_mute(&d->sy);
    d->eof = d->first = 0;
    d->drop = 0;
    if (d->total_out >= 0) {
        d->left = d->total_out - (long long)(t * d->rate);
        if (d->left < 0) d->left = 0;
    }
    return 0;
}

static void dec_close(dec_t *d)
{
    if (d->fl) FLAC__stream_decoder_delete(d->fl);
    free(d->m4.sx_off);
    free(d->m4.sx_t);
    if (d->mad) {
        mad_synth_finish(&d->sy);
        mad_frame_finish(&d->mf);
        mad_stream_finish(&d->ms);
    }
    free(d->in);
    free(d->pcm);
}

/* ---------- JSON: мелочи ---------- */
static const char *jstr(cJSON *o, const char *k)
{
    return cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
}

/* id из JSON: строка или число */
static void jtxt(cJSON *v, char *out, size_t sz)
{
    if (cJSON_IsString(v)) snprintf(out, sz, "%s", v->valuestring);
    else if (cJSON_IsNumber(v)) snprintf(out, sz, "%.0f", v->valuedouble);
    else out[0] = 0;
}

static int all_digits(const char *s)
{
    if (!*s) return 0;
    for (; *s; s++) if (!isdigit((unsigned char)*s)) return 0;
    return 1;
}

MAYBE_UNUSED static void bput(buf_t *b, const char *s)
{
    buf_add(b, s, strlen(s));
}

/* для тела application/x-www-form-urlencoded */
MAYBE_UNUSED static void bput_esc(buf_t *b, const char *s)
{
    char h[4];
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') buf_add(b, s, 1);
        else { snprintf(h, sizeof h, "%%%02X", c); buf_add(b, h, 3); }
    }
}

/* ---------- треки ---------- */
typedef struct {
    char tid[32], aid[32], title[512], artist[512], album[512], cover[512];
    double dur;                   /* с */
    int ok;                       /* можно играть */
} qtrack_t;

typedef struct { qtrack_t *v; int n, cap; } qlist_t;

/* служба даёт: трек из ответа её API */
static int track_fields(cJSON *t, qtrack_t *q);

static void ql_push(qlist_t *l, cJSON *t)
{
    if (!t) return;
    if (l->n == l->cap) {
        int c = l->cap ? l->cap * 2 : 64;
        qtrack_t *nv = realloc(l->v, (size_t)c * sizeof *nv);
        if (!nv) return;
        l->v = nv; l->cap = c;
    }
    if (track_fields(t, &l->v[l->n]) == 0) l->n++;
}

static void ql_arr(qlist_t *l, cJSON *arr)
{
    cJSON *t;
    cJSON_ArrayForEach(t, arr) ql_push(l, t);
}

static cJSON *ql_json(const qlist_t *l)
{
    cJSON *a = cJSON_CreateArray();
    for (int i = 0; i < l->n; i++) {
        const qtrack_t *q = &l->v[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", q->tid);
        cJSON_AddStringToObject(o, "a", q->aid);
        cJSON_AddStringToObject(o, "title", q->title);
        cJSON_AddStringToObject(o, "artist", q->artist);
        cJSON_AddStringToObject(o, "album", q->album);
        cJSON_AddStringToObject(o, "cover", q->cover);
        cJSON_AddNumberToObject(o, "dur", q->dur);
        cJSON_AddBoolToObject(o, "ok", q->ok);
        cJSON_AddItemToArray(a, o);
    }
    return a;
}

/* ---------- очередь ---------- */
typedef struct {
    qtrack_t t;
    long id;                                         /* номер песни в очереди, растёт */
    char sid[160], batch[160], seed[160];            /* трек волны: сессия, партия, сид; иначе sid пусто */
} qent_t;

enum { PS_STOP, PS_PLAY, PS_PAUSE };
#define W_NONE (1LL << 62)                           /* w0: трек ещё не начат */

/* Очередь и что играет — под g_pl_mx. cur — песня, которую декодирует плеер; aud — что звучит:
 * при смене трека без паузы cur меняется раньше, aud — когда доиграет буфер ALSA */
static struct {
    qent_t *q;
    int n, cap;
    long next_id, cur, aud;
    int state;
    double seek;                                     /* >= 0 — перемотать cur сюда, с */
    double s0;                                       /* место aud, с которого идёт счёт, с */
    long long w0, played;                            /* кадров записано в ALSA к началу aud; сыграно */
    unsigned rate, ch, bits;                         /* формат aud */
    unsigned orate;                                  /* частота в ALSA (после 48 -> 44,1 кГц) — для места */
    int kbps;
    double dur;
    char codec[8];
    int idle;                                        /* вывод ALSA закрыт */
} g_pl = { .next_id = 1, .cur = -1, .aud = -1, .seek = -1, .w0 = W_NONE, .idle = 1 };
static pthread_mutex_t g_pl_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pl_cv;                       /* команды плееру, вывод закрыт */
static pthread_cond_t g_ev_cv;                       /* сменилось, что звучит, — сторожу волны */

/* дальше — под g_pl_mx */
static int q_idx(long id)
{
    if (id < 0) return -1;
    for (int i = 0; i < g_pl.n; i++)
        if (g_pl.q[i].id == id) return i;
    return -1;
}

/* n треков в очередь с места at (g_pl.n — в конец) */
static int q_insert(int at, const qtrack_t *v, int n, const char *sid, const char *batch, const char *seed)
{
    if (g_pl.n + n > g_pl.cap) {
        int c = g_pl.cap ? g_pl.cap : 64;
        while (c < g_pl.n + n) c *= 2;
        qent_t *nq = realloc(g_pl.q, (size_t)c * sizeof *nq);
        if (!nq) return 0;
        g_pl.q = nq;
        g_pl.cap = c;
    }
    memmove(g_pl.q + at + n, g_pl.q + at, (size_t)(g_pl.n - at) * sizeof *g_pl.q);
    g_pl.n += n;
    for (int i = 0; i < n; i++) {
        qent_t *e = &g_pl.q[at + i];
        memset(e, 0, sizeof *e);
        e->t = v[i];
        e->id = g_pl.next_id++;
        if (sid) {
            snprintf(e->sid, sizeof e->sid, "%s", sid);
            snprintf(e->batch, sizeof e->batch, "%s", batch ? batch : "");
            snprintf(e->seed, sizeof e->seed, "%s", seed ? seed : "");
        }
    }
    return n;
}

static int q_add(const qtrack_t *v, int n, const char *sid, const char *batch, const char *seed)
{
    return q_insert(g_pl.n, v, n, sid, batch, seed);
}

/* место aud, с */
static double pl_el(void)
{
    if (g_pl.state == PS_STOP) return 0;
    long long f = g_pl.played - g_pl.w0;
    return g_pl.s0 + (g_pl.orate && f > 0 ? (double)f / g_pl.orate : 0);
}

/* играть песню i с места t (state — PS_PLAY или PS_PAUSE) */
static void pl_go(int i, double t, int state)
{
    g_pl.cur = g_pl.aud = g_pl.q[i].id;
    g_pl.state = state;
    g_pl.seek = t;
    g_pl.s0 = t;
    g_pl.w0 = W_NONE;
    g_pl.rate = g_pl.orate = g_pl.ch = g_pl.bits = 0;
    g_pl.kbps = 0;
    g_pl.dur = 0;
    g_pl.codec[0] = 0;
    g_gen++;
    pthread_cond_broadcast(&g_pl_cv);
    pthread_cond_broadcast(&g_ev_cv);
}

static void pl_stop(void)
{
    g_pl.state = PS_STOP;
    g_pl.seek = -1;
    g_pl.s0 = 0;
    g_pl.w0 = W_NONE;
    g_gen++;
    pthread_cond_broadcast(&g_pl_cv);
    pthread_cond_broadcast(&g_ev_cv);
}

static void q_clear(void)
{
    g_pl.n = 0;
    g_pl.cur = g_pl.aud = -1;
    pl_stop();
}

/* ---------- вывод в ALSA (только поток плеера) ---------- */
static struct {
    snd_pcm_t *pcm;
    unsigned rate, ch, bits;                         /* поток */
    int bps, width, shift;                           /* байт на сэмпл ALSA, бит в нём, сдвиг сэмпла влево */
    snd_pcm_uframes_t buffer, period;
    long long w;                                     /* кадров записано с открытия или сброса */
    unsigned char *cb;
    size_t ccap;
    int32_t *hist;                                   /* последние записанные кадры (буфер ALSA) — для паузы */
    size_t hcap, hpos, hn;                           /* вместимость, куда писать, сколько есть — в кадрах */
} g_out;

static void rs_drop(void);

static void out_close(void)
{
    rs_drop();
    if (!g_out.pcm) return;
    snd_pcm_drop(g_out.pcm);
    snd_pcm_close(g_out.pcm);
    g_out.pcm = NULL;
    g_out.w = 0;
    logm(1, "ALSA: закрыт");
    pthread_mutex_lock(&g_pl_mx);
    g_pl.idle = 1;
    g_pl.played = 0;
    pthread_cond_broadcast(&g_pl_cv);
    pthread_mutex_unlock(&g_pl_mx);
}

/* Открытый вывод подходит потоку: та же частота и каналы, сэмпл помещается в контейнер */
static int out_fits(unsigned rate, unsigned ch, unsigned bits)
{
    return g_out.pcm && g_out.rate == rate && g_out.ch == ch && (int)bits <= g_out.width;
}

/* Открыть g_dev под формат потока, как MPD с auto_format/auto_resample no: частота — только
 * своя, сэмпл — без изменений, в 32-битном контейнере (младшие биты — нули). Контейнер один на
 * 16 и 24 бита: смена разрядности между треками не переоткрывает устройство, на I2S такты не
 * останавливаются и ЦАП не теряет захват. Биты на линии те же: слот I2S и так 32-битный */
static int out_open(unsigned rate, unsigned ch, unsigned bits, char *err, size_t esz)
{
    if (out_fits(rate, ch, bits)) {
        if (g_out.bits != bits) {
            g_out.bits = bits;
            g_out.shift = g_out.width - (int)bits;
            logm(0, "ALSA %s: %u бит в том же %u-битном контейнере", g_dev, bits, g_out.width);
        }
        return 0;
    }
    out_close();
    static const struct { snd_pcm_format_t f; int bytes, width; } fm[] = {
        { SND_PCM_FORMAT_S16_LE, 2, 16 }, { SND_PCM_FORMAT_S24_LE, 4, 24 },
        { SND_PCM_FORMAT_S32_LE, 4, 32 }, { SND_PCM_FORMAT_S24_3LE, 3, 24 },
    };
    /* сначала 32 бита, потом 24 в 4 байтах: в них поместится и следующий трек другой разрядности */
    static const int o16[] = { 2, 1, 0, 3, -1 }, o24[] = { 2, 1, 3, -1 }, o32[] = { 2, -1 };
    const int *ord = bits <= 16 ? o16 : bits <= 24 ? o24 : o32;
    snd_pcm_t *p;
    snd_pcm_hw_params_t *hw;
    snd_pcm_sw_params_t *sw;
    int e = snd_pcm_open(&p, g_dev, SND_PCM_STREAM_PLAYBACK, 0), k = -1;
    if (e < 0) { snprintf(err, esz, "ALSA %s: %s", g_dev, snd_strerror(e)); return -1; }
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(p, hw);
    snd_pcm_hw_params_set_rate_resample(p, hw, 0);
    snd_pcm_hw_params_set_access(p, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (snd_pcm_hw_params_set_channels(p, hw, ch) < 0) {
        snprintf(err, esz, "ALSA: %u канала не поддерживаются", ch);
        goto fail;
    }
    for (const int *o = ord; *o >= 0 && k < 0; o++)
        if (!snd_pcm_hw_params_test_format(p, hw, fm[*o].f)) k = *o;
    if (k < 0 || snd_pcm_hw_params_set_format(p, hw, fm[k].f) < 0) {
        snprintf(err, esz, "ALSA: нет формата для %u бит", bits);
        goto fail;
    }
    if (snd_pcm_hw_params_set_rate(p, hw, rate, 0) < 0) {
        snprintf(err, esz, "ALSA: частота %u Гц не поддерживается", rate);
        goto fail;
    }
    unsigned bt = 500000, pt;                        /* буфер и период — как у MPD */
    snd_pcm_hw_params_set_buffer_time_near(p, hw, &bt, NULL);
    pt = bt / 4;
    snd_pcm_hw_params_set_period_time_near(p, hw, &pt, NULL);
    if ((e = snd_pcm_hw_params(p, hw)) < 0) {
        snprintf(err, esz, "ALSA: %s", snd_strerror(e));
        goto fail;
    }
    snd_pcm_hw_params_get_buffer_size(hw, &g_out.buffer);
    snd_pcm_hw_params_get_period_size(hw, &g_out.period, NULL);
    snd_pcm_sw_params_alloca(&sw);
    snd_pcm_sw_params_current(p, sw);
    snd_pcm_sw_params_set_start_threshold(p, sw, g_out.buffer - g_out.period);
    snd_pcm_sw_params_set_avail_min(p, sw, g_out.period);
    snd_pcm_sw_params(p, sw);
    g_out.pcm = p;
    g_out.rate = rate;
    g_out.ch = ch;
    g_out.bits = bits;
    g_out.bps = fm[k].bytes;
    g_out.width = fm[k].width;
    g_out.shift = fm[k].width - (int)bits;
    g_out.w = 0;
    g_out.hpos = g_out.hn = 0;
    if (g_out.hcap < g_out.buffer * ch) {
        free(g_out.hist);
        g_out.hist = malloc(g_out.buffer * ch * sizeof *g_out.hist);
        g_out.hcap = g_out.hist ? g_out.buffer * ch : 0;
    }
    logm(0, "ALSA %s: %u Гц, %u бит в %s, буфер %lu, период %lu", g_dev, rate, bits,
         snd_pcm_format_name(fm[k].f), (unsigned long)g_out.buffer, (unsigned long)g_out.period);
    pthread_mutex_lock(&g_pl_mx);
    g_pl.idle = 0;
    pthread_mutex_unlock(&g_pl_mx);
    return 0;
fail:
    snd_pcm_close(p);
    return -1;
}

/* кадры int32, сдвинутые на sh -> формат ALSA -> устройство; -1 — устройство отказало.
 * В кольцо hist — уже сдвинутые: разрядность может смениться, пока они лежат в буфере */
static int out_write_sh(const int32_t *s, size_t frames, int sh)
{
    size_t ns = frames * g_out.ch, need = ns * (size_t)g_out.bps;
    if (need > g_out.ccap) {
        unsigned char *nb = realloc(g_out.cb, need);
        if (!nb) return -1;
        g_out.cb = nb;
        g_out.ccap = need;
    }
    unsigned char *o = g_out.cb;
    for (size_t i = 0; i < ns; i++) {
        uint32_t v = (uint32_t)s[i] << sh;
        o[0] = (unsigned char)v;
        o[1] = (unsigned char)(v >> 8);
        if (g_out.bps > 2) o[2] = (unsigned char)(v >> 16);
        if (g_out.bps > 3) o[3] = (unsigned char)(v >> 24);
        o += g_out.bps;
    }
    size_t hf = g_out.hcap / g_out.ch;               /* копия — в кольцо hist */
    for (size_t i = frames > hf ? frames - hf : 0; hf && i < frames; ) {
        size_t k = frames - i < hf - g_out.hpos ? frames - i : hf - g_out.hpos;
        const int32_t *from = s + i * g_out.ch;
        int32_t *to = g_out.hist + g_out.hpos * g_out.ch;
        for (size_t j = 0; j < k * g_out.ch; j++)
            to[j] = (int32_t)((uint32_t)from[j] << sh);
        g_out.hpos = (g_out.hpos + k) % hf;
        g_out.hn = g_out.hn + k > hf ? hf : g_out.hn + k;
        i += k;
    }
    o = g_out.cb;
    while (frames) {
        snd_pcm_sframes_t w = snd_pcm_writei(g_out.pcm, o, frames);
        if (w == -EAGAIN || w == -EINTR) continue;
        if (w < 0) {
            if (snd_pcm_recover(g_out.pcm, (int)w, 1) < 0) {
                logm(0, "ALSA: %s", snd_strerror((int)w));
                return -1;
            }
            logm(0, "ALSA: %s, дальше", snd_strerror((int)w));
            continue;
        }
        o += (size_t)w * g_out.ch * (size_t)g_out.bps;
        frames -= (size_t)w;
        g_out.w += w;
    }
    return 0;
}

/* кадры трека (сэмпл в младших битах) -> устройство */
static int out_write(const int32_t *s, size_t frames)
{
    return out_write_sh(s, frames, g_out.shift);
}

/* Поток ALSA не останавливаем, пока играем: остановка (и пауза ALSA) на I2S гасит такты, ЦАП
 * потом секунду-другую ловит их заново и молчит. Поэтому записанное, но не сыгранное забираем
 * назад (snd_pcm_rewind), а когда писать нечего — подкладываем тишину */

/* забрать назад несыгранное, кроме периода и ещё 20 мс: указатель DMA на этом драйвере сдвигается
 * раз в период, и на столько DMA может уже уйти вперёд; keep — копия забранного (освободить).
 * Сколько кадров забрано */
static size_t out_unwrite(int32_t **keep)
{
    if (keep) *keep = NULL;
    if (!g_out.pcm) return 0;
    snd_pcm_sframes_t r = snd_pcm_rewindable(g_out.pcm), m = (snd_pcm_sframes_t)g_out.period + g_out.rate / 50;
    r = r > m ? r - m : 0;
    if (r > (snd_pcm_sframes_t)g_out.hn) r = (snd_pcm_sframes_t)g_out.hn;
    if (r > 0) r = snd_pcm_rewind(g_out.pcm, (snd_pcm_uframes_t)r);
    if (r <= 0) return 0;
    size_t n = (size_t)r, hf = g_out.hcap / g_out.ch, at = (g_out.hpos + hf - n) % hf;
    if (keep && (*keep = malloc(n * g_out.ch * sizeof **keep)))
        for (size_t i = 0, a = at; i < n; ) {
            size_t k = n - i < hf - a ? n - i : hf - a;
            memcpy(*keep + i * g_out.ch, g_out.hist + a * g_out.ch, k * g_out.ch * sizeof **keep);
            i += k;
            a = (a + k) % hf;
        }
    g_out.hpos = at;
    g_out.hn -= n;
    g_out.w -= r;
    return n;
}

/* в устройстве меньше периода и 0,2 с — дописать тишины до этого; сколько дописано */
static size_t out_idle(void)
{
    if (!g_out.pcm || snd_pcm_state(g_out.pcm) != SND_PCM_STATE_RUNNING) return 0;
    snd_pcm_sframes_t av = snd_pcm_avail_update(g_out.pcm), want = (snd_pcm_sframes_t)g_out.period + g_out.rate / 5;
    if (av < 0) return 0;
    snd_pcm_sframes_t q = (snd_pcm_sframes_t)g_out.buffer - av, n = want - q;
    if (n <= 0) return 0;
    if (n > av) n = av;
    int32_t *z = calloc((size_t)n * g_out.ch, sizeof *z);
    if (!z || out_write(z, (size_t)n)) n = 0;
    free(z);
    return (size_t)n;
}

/* ---------- 48 -> 44,1 кГц ----------
 * На плате может стоять только генератор 44,1 кГц (RESAMPLE_48=1 в /etc/i2s.conf): трек
 * 48 кГц на нём звучит на 8 % медленнее. Тогда треки семейства 48 кГц (48, 96, 192 кГц)
 * пересчитывает soxr в то же кратное 44,1 кГц (x147/160). Треки 44,1 кГц сюда не попадают
 * и идут в ALSA как есть, бит в бит. Выход — полные 32 бита (soxr сам ограничивает пики).
 * Ресемплер живёт от трека к треку той же частоты: стык треков без паузы считается как один
 * поток, хвост фильтра прошлого трека не обрезается. Только поток плеера */
static struct {
    soxr_t s;
    unsigned irate, orate, ch;
    int tail;                                        /* в soxr — данные трека: выпустить или сбросить */
    int32_t *in, *out;
    size_t icap, ocap;                               /* сэмплов */
    double cpu;                                      /* с процессора на soxr за трек */
    long long frames;                                /* кадров выдано за трек */
} g_rs;

/* RESAMPLE_48=1 в i2s.conf: читаем на каждый трек, переключатель в веб-интерфейсе — без перезапуска */
static int rs_wanted(void)
{
    FILE *f = fopen(g_i2s_f, "r");
    char l[128];
    int on = 0;
    if (!f) return 0;
    while (fgets(l, sizeof l, f))
        if (!strncmp(l, "RESAMPLE_48=", 12)) on = atoi(l + 12) == 1;
    fclose(f);
    return on;
}

/* частота вывода для частоты трека: только семейство 48 кГц уходит в 44,1 */
static unsigned rs_rate(unsigned rate, int on)
{
    return on && rate % 48000 == 0 ? rate / 160 * 147 : rate;
}

static double cpu_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

/* сколько soxr стоил за трек — по журналу видно, тянет ли процессор */
static void rs_stat(void)
{
    if (g_rs.frames > 0)
        logm(0, "soxr %u -> %u Гц: %.0f с звука, процессор %.1f%%", g_rs.irate, g_rs.orate,
             (double)g_rs.frames / g_rs.orate, 100.0 * g_rs.cpu * g_rs.orate / (double)g_rs.frames);
    g_rs.cpu = 0;
    g_rs.frames = 0;
}

/* сбросить, что в soxr (перемотка, команда, закрытие вывода) */
static void rs_drop(void)
{
    if (g_rs.s && g_rs.tail) soxr_clear(g_rs.s);
    g_rs.tail = 0;
}

/* in кадров через soxr в устройство; in == NULL — выпустить остаток (конец потока) */
static int rs_run(const int32_t *in, size_t frames)
{
    const size_t of = 4096;                          /* кадров за вызов */
    if (g_rs.ocap < of * g_rs.ch) {
        int32_t *p = realloc(g_rs.out, of * g_rs.ch * sizeof *p);
        if (!p) return -1;
        g_rs.out = p;
        g_rs.ocap = of * g_rs.ch;
    }
    for (;;) {
        size_t idone = 0, odone = 0;
        double t0 = cpu_s();
        soxr_error_t e = soxr_process(g_rs.s, in, in ? frames : 0, &idone, g_rs.out, of, &odone);
        g_rs.cpu += cpu_s() - t0;
        if (e) { logm(0, "soxr: %s", e); return -1; }
        if (odone && out_write_sh(g_rs.out, odone, 0)) return -1;
        g_rs.frames += (long long)odone;
        if (in) {
            in += idone * g_rs.ch;
            frames -= idone;
            if (odone < of && (!frames || !idone)) return 0;
        } else if (!odone) {
            return 0;
        }
    }
}

/* хвост фильтра — в устройство (дальше трек другой частоты или конец очереди) */
static int rs_flush(void)
{
    if (!g_rs.s || !g_rs.tail) return 0;
    int r = g_out.pcm ? rs_run(NULL, 0) : 0;
    soxr_clear(g_rs.s);
    g_rs.tail = 0;
    return r;
}

/* ресемплер под трек: тот же, если частота и каналы прежние (стык без щелчка) */
static int rs_start(unsigned irate, unsigned orate, unsigned ch, char *err, size_t esz)
{
    if (g_rs.s && g_rs.irate == irate && g_rs.orate == orate && g_rs.ch == ch) return 0;
    rs_flush();
    if (g_rs.s) soxr_delete(g_rs.s);
    soxr_io_spec_t io = soxr_io_spec(SOXR_INT32_I, SOXR_INT32_I);
    soxr_quality_spec_t q = soxr_quality_spec(SOXR_VHQ, 0);     /* линейная фаза */
    soxr_error_t e = NULL;
    g_rs.s = soxr_create(irate, orate, ch, &e, &io, &q, NULL);
    if (!g_rs.s || e) {
        if (g_rs.s) soxr_delete(g_rs.s);
        g_rs.s = NULL;
        snprintf(err, esz, "soxr %u -> %u Гц: %s", irate, orate, e ? e : "не создан");
        return -1;
    }
    g_rs.irate = irate;
    g_rs.orate = orate;
    g_rs.ch = ch;
    g_rs.tail = 0;
    logm(0, "soxr: %u -> %u Гц, %u кан.", irate, orate, ch);
    return 0;
}

/* кадры трека (bits значащих в младших битах) -> во весь int32 -> soxr -> устройство */
static int rs_write(const int32_t *s, size_t frames, unsigned bits)
{
    size_t ns = frames * g_rs.ch;
    if (ns > g_rs.icap) {
        int32_t *p = realloc(g_rs.in, ns * sizeof *p);
        if (!p) return -1;
        g_rs.in = p;
        g_rs.icap = ns;
    }
    int sh = 32 - (int)bits;
    for (size_t i = 0; i < ns; i++) g_rs.in[i] = (int32_t)((uint32_t)s[i] << sh);
    g_rs.tail = 1;
    return rs_run(g_rs.in, frames);
}

/* ---------- плеер ---------- */
/* трек, который плеер начал писать в ALSA: станет aud, когда доиграет буфер прошлого */
static struct {
    int on;
    long id;
    unsigned gen;
    long long w;                                     /* g_out.w в его начале */
    double s0, dur;
    unsigned rate, ch, bits, orate;
    int kbps;
    char codec[8];
} g_pend;

static void pend_set(const qent_t *e, const dec_t *d, unsigned gen, double s0)
{
    g_pend.on = 1;
    g_pend.id = e->id;
    g_pend.gen = gen;
    g_pend.w = g_out.w;
    g_pend.s0 = s0;
    g_pend.dur = d->dur;
    g_pend.rate = d->rate;
    g_pend.orate = g_out.rate;
    g_pend.ch = d->ch;
    g_pend.bits = d->bits;
    g_pend.kbps = d->kbps;
    snprintf(g_pend.codec, sizeof g_pend.codec, "%s", d->flac ? "FLAC" : "MP3");
}

/* сколько сыграно; начатый трек зазвучал (или выбран командой) — он теперь aud */
static void pl_progress(void)
{
    snd_pcm_sframes_t dl = 0;
    if (!g_out.pcm || snd_pcm_delay(g_out.pcm, &dl) < 0 || dl < 0) dl = 0;
    pthread_mutex_lock(&g_pl_mx);
    g_pl.played = g_out.w - dl;
    if (g_pend.on && g_pend.gen == g_gen && (g_pl.aud == g_pend.id || g_pl.played >= g_pend.w)) {
        g_pend.on = 0;
        g_pl.aud = g_pend.id;
        g_pl.s0 = g_pend.s0;
        g_pl.w0 = g_pend.w;
        g_pl.dur = g_pend.dur;
        g_pl.rate = g_pend.rate;
        g_pl.orate = g_pend.orate;
        g_pl.ch = g_pend.ch;
        g_pl.bits = g_pend.bits;
        g_pl.kbps = g_pend.kbps;
        snprintf(g_pl.codec, sizeof g_pl.codec, "%s", g_pend.codec);
        pthread_cond_broadcast(&g_ev_cv);
    }
    pthread_mutex_unlock(&g_pl_mx);
}

/* доиграть записанное; 1 — пришла команда */
static int out_drain(unsigned gen)
{
    while (g_out.pcm) {
        if (g_gen != gen) return 1;
        snd_pcm_state_t st = snd_pcm_state(g_out.pcm);
        snd_pcm_sframes_t dl = 0;
        if (st == SND_PCM_STATE_PREPARED) snd_pcm_start(g_out.pcm);   /* короткий трек не набрал порога */
        else if (st != SND_PCM_STATE_RUNNING || snd_pcm_delay(g_out.pcm, &dl) < 0 || dl <= 0) return 0;
        pl_progress();
        usleep(20000);
    }
    return 0;
}

/* тишина, пока плеер ждёт данных трека: место звучащего трека на неё не сдвигается */
static void src_idle(void)
{
    size_t n = out_idle();
    if (!n || g_pend.on) return;
    pthread_mutex_lock(&g_pl_mx);
    if (g_pl.w0 != W_NONE) g_pl.w0 += (long long)n;
    pthread_mutex_unlock(&g_pl_mx);
}

/* Пауза: несыгранное — назад, пока пауза — тишина; при продолжении тишину — назад, несыгранное
 * пишем заново. Такты I2S всё время идут, ЦАП не замолкает */
static void pl_pause(unsigned gen)
{
    int32_t *keep;
    snd_pcm_sframes_t dl = 0;
    if (snd_pcm_delay(g_out.pcm, &dl) < 0) dl = -1;
    size_t n = out_unwrite(&keep);
    long long wr = g_out.w;                          /* сюда вернётся несыгранное */
    logm(1, "пауза: в буфере %ld, забрано назад %zu", (long)dl, n);
    pthread_mutex_lock(&g_pl_mx);
    long long w0 = g_pl.w0;
    if (w0 != W_NONE) {                              /* на паузе место стоит */
        if (g_pl.orate) g_pl.s0 += (double)(wr - w0) / g_pl.orate;
        g_pl.w0 = W_NONE;
    }
    while (g_pl.state == PS_PAUSE && g_gen == gen && g_pl.seek < 0) {
        pthread_mutex_unlock(&g_pl_mx);
        out_idle();
        pthread_mutex_lock(&g_pl_mx);
        cond_wait_ms(&g_pl_cv, &g_pl_mx, 50);
    }
    int go = g_pl.state == PS_PLAY && g_gen == gen && g_pl.seek < 0;
    pthread_mutex_unlock(&g_pl_mx);
    out_unwrite(NULL);                               /* тишину — назад */
    if (go) {
        long long at = g_out.w;
        if (g_pend.on && g_pend.w >= wr) g_pend.w += at - wr;
        if (keep) out_write_sh(keep, n, 0);         /* из hist: уже сдвинуты */
        pthread_mutex_lock(&g_pl_mx);
        if (w0 != W_NONE && g_pl.w0 == W_NONE) g_pl.w0 = at;
        pthread_mutex_unlock(&g_pl_mx);
        pl_progress();
    }
    free(keep);
}

static int player_active(void);

/* играть трек до конца: 0 — доигран, 1 — команда, -1 — трек не играется, -2 — нет вывода */
static int play_track(const qent_t *e, unsigned gen, double seek)
{
    char err[300] = "";
    dec_t d;
    memset(&d, 0, sizeof d);
    if (!player_active()) { logm(0, CORE_TITLE " не выбрана плеером Фокса"); return -2; }
    if (!(d.src = src_open(e->t.tid, gen))) return -1;
    int rc = dec_open(&d, err, sizeof err);
    if (!rc && seek > 0 && dec_seek(&d, seek)) seek = 0;
    /* семейство 48 кГц без генератора 48 кГц — через soxr в 44,1, в полных 32 битах */
    unsigned orate = rc ? 0 : rs_rate(d.rate, rs_wanted()), obits = d.bits;
    int rs = !rc && orate != d.rate;
    if (rs) obits = 32;
    if (!rc && g_rs.tail && !(rs && g_rs.irate == d.rate && g_rs.ch == d.ch))
        rs_flush();                                  /* хвост прошлого трека — пока вывод под него */
    if (!rc && g_out.pcm && !out_fits(orate, d.ch, obits)) {
        rc = out_drain(gen);                         /* формат другой: сначала доиграть прошлый */
        if (!rc) out_close();
    }
    if (!rc && out_open(orate, d.ch, obits, err, sizeof err)) rc = -2;
    if (!rc && rs && rs_start(d.rate, orate, d.ch, err, sizeof err)) rc = -2;
    if (!rc) {
        pend_set(e, &d, gen, seek);
        pl_progress();
    }
    while (!rc && g_gen == gen) {
        pthread_mutex_lock(&g_pl_mx);
        int st = g_pl.state;
        double sk = g_pl.seek;
        g_pl.seek = -1;
        pthread_mutex_unlock(&g_pl_mx);
        if (sk >= 0) {                               /* перемотка в этом же треке */
            out_unwrite(NULL);
            if (rs) rs_drop();
            if (dec_seek(&d, sk)) logm(0, "трек %s: перемотка на %.0f с не вышла", e->t.tid, sk);
            pend_set(e, &d, gen, sk);
            pl_progress();
            continue;
        }
        if (st == PS_PAUSE) { pl_pause(gen); continue; }
        if (st != PS_PLAY) break;
        long n = dec_read(&d);
        if (n <= 0) { rc = n ? -1 : 0; break; }
        for (size_t off = 0; off < d.pn && g_gen == gen; ) {   /* по периоду: команды не ждут */
            size_t k = d.pn - off < g_out.period ? d.pn - off : g_out.period;
            if (rs ? rs_write(d.pcm + off * d.ch, k, d.bits) : out_write(d.pcm + off * d.ch, k)) { rc = -2; break; }
            off += k;
            pl_progress();
        }
    }
    if (g_gen != gen) {
        out_unwrite(NULL);                           /* дальше — следующий трек или тишина */
        rc = 1;
    } else if (rc == -1 || (rc == -2 && err[0])) {
        logm(0, "трек %s: %s", e->t.tid, err[0] ? err : "оборвался");
    }
    if (rs) {
        if (rc) rs_drop();                           /* доигран — хвост остаётся в soxr до стыка */
        rs_stat();
    }
    dec_close(&d);
    src_close(d.src);
    return rc;
}

static void *player_thread(void *arg)
{
    (void)arg;
    int errs = 0;
    pthread_mutex_lock(&g_pl_mx);
    for (;;) {
        int i = q_idx(g_pl.cur);
        if (g_pl.state != PS_PLAY || i < 0) {
            if (g_pl.state == PS_PLAY) pl_stop();
            if (g_pl.state == PS_STOP && g_out.pcm) {
                pthread_mutex_unlock(&g_pl_mx);
                out_close();
                pthread_mutex_lock(&g_pl_mx);
                continue;
            }
            if (g_pl.state == PS_PAUSE && g_out.pcm) {   /* пауза между треками: такты не гасить */
                pthread_mutex_unlock(&g_pl_mx);
                out_idle();
                pthread_mutex_lock(&g_pl_mx);
                cond_wait_ms(&g_pl_cv, &g_pl_mx, 50);
                continue;
            }
            pthread_cond_wait(&g_pl_cv, &g_pl_mx);
            continue;
        }
        qent_t e = g_pl.q[i];
        unsigned gen = g_gen;
        double seek = g_pl.seek > 0 ? g_pl.seek : 0;
        g_pl.seek = -1;
        pthread_mutex_unlock(&g_pl_mx);
        int r = play_track(&e, gen, seek);
        pthread_mutex_lock(&g_pl_mx);
        if (r == 1 || g_gen != gen) continue;        /* команда: что играть, уже решено */
        errs = r ? errs + 1 : 0;
        if (r == -2 || errs >= 3) {                  /* нет вывода или три трека подряд не играют */
            errs = 0;
            pl_stop();
            continue;
        }
        i = q_idx(e.id);
        if (i >= 0 && i + 1 < g_pl.n) {              /* дальше по очереди, без паузы */
            g_pl.cur = g_pl.q[i + 1].id;
            continue;
        }
        pthread_mutex_unlock(&g_pl_mx);               /* очередь кончилась: доиграть буфер */
        rs_flush();
        int c = out_drain(gen);
        pthread_mutex_lock(&g_pl_mx);
        if (!c && g_gen == gen) pl_stop();
    }
    return NULL;
}

/* Фокс сейчас за этой службой: CORE_ACTIVE — есть файл (ставит и убирает /etc/rc.pure/S95<svc>);
 * иначе процесс и запущен только выбранным плеером */
static int player_active(void)
{
    return !g_active_f[0] || !access(g_active_f, F_OK);
}

/* активный плеер Фокса (naa, scream, ymusic...) */
static void active_service(char *out, size_t sz)
{
    char b[16384];
    out[0] = 0;
    if (!read_small_file("/tmp/system_status.json", b, sizeof b)) {
        cJSON *j = cJSON_Parse(b);
        const char *s = jstr(j, "active_service");
        if (s) snprintf(out, sz, "%s", s);
        cJSON_Delete(j);
    }
    if (!out[0]) read_small_file("/tmp/active_service", out, sz);
}

/* служба должна быть плеером Фокса (как её кнопка на главной). Без CORE_ACTIVE процесс живёт,
 * только пока она выбрана: переключать нечего */
static int ensure_player(void)
{
    char svc[32];
    struct stat sb;
    if (!g_active_f[0]) return 0;
    if (player_active() && stat("/etc/usb_to_i2s.state", &sb)) return 0;
    active_service(svc, sizeof svc);
    logm(0, "переключение на " CORE_TITLE " (был %s)", svc[0] ? svc : "?");
    CURL *c = curl_easy_init();
    if (c) {
        buf_t b = {0};
        curl_easy_setopt(c, CURLOPT_URL, "http://127.0.0.1/handle_service.php");
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, "service=" CORE_SVC);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb_mem);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_perform(c);
        curl_easy_cleanup(c);
        free(b.p);
    }
    for (int i = 0; i < 50 && !player_active(); i++) usleep(100000);
    return player_active() ? 0 : -1;
}

/* очередь: заменить (или дописать) и играть с v[start]; sid — треки волны.
 * Число добавленных, -1 — нечего играть, -2 — плеер не включился */
static int queue_play(qtrack_t *v, int n, int start, int append, const char *sid, const char *batch,
                      const char *seed, char *err, size_t esz)
{
    int m = 0, st = 0;
    for (int i = 0; i < n; i++) {                      /* недоступные — вон */
        if (i == start) st = m;
        if (v[i].ok) v[m++] = v[i];
    }
    if (!m) { snprintf(err, esz, "нет доступных треков"); return -1; }
    if (st >= m) st = m - 1;
    if (m > MAX_QUEUE) {                                /* окно с выбранного трека */
        int from = st < m - MAX_QUEUE ? st : m - MAX_QUEUE;
        v += from; m = MAX_QUEUE; st -= from;
    }
    if (ensure_player()) { snprintf(err, esz, "не удалось включить плеер " CORE_TITLE); return -2; }
    pthread_mutex_lock(&g_pl_mx);
    if (!append) q_clear();
    int base = g_pl.n, k = q_add(v, m, sid, batch, seed);
    if (k && !append) pl_go(st, 0, PS_PLAY);
    else if (k && g_pl.state != PS_PLAY) pl_go(base, 0, PS_PLAY);
    pthread_mutex_unlock(&g_pl_mx);
    if (!k) { snprintf(err, esz, "нет памяти под очередь"); return -1; }
    return k;
}

/* песня очереди для /now и /queue; e NULL — пустая */
static cJSON *ent_json(const qent_t *e, int pos)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "song", pos > 0 ? pos : 0);
    cJSON_AddBoolToObject(o, "ym", e != NULL);
    cJSON_AddStringToObject(o, "id", e ? e->t.tid : "");
    cJSON_AddStringToObject(o, "a", e ? e->t.aid : "");
    cJSON_AddStringToObject(o, "title", e ? e->t.title : "");
    cJSON_AddStringToObject(o, "artist", e ? e->t.artist : "");
    cJSON_AddStringToObject(o, "album", e ? e->t.album : "");
    cJSON_AddNumberToObject(o, "dur", e ? e->t.dur : 0);
    cJSON_AddStringToObject(o, "cover", e ? e->t.cover : "");
    return o;
}

MAYBE_UNUSED static double mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Соседи песни в очереди — заранее: начало файла в памяти (pre_fill), заодно
 * ссылка в кэше и соединения в общем пуле */
static void *prefetch_thread(void *arg)
{
    long id = (long)(intptr_t)arg;
    char next[32] = "", prev[32] = "";
    sleep(3);                                  /* не мешать началу текущего трека */
    pthread_mutex_lock(&g_pl_mx);
    int i = q_idx(id);
    if (i >= 0 && i + 1 < g_pl.n) snprintf(next, sizeof next, "%s", g_pl.q[i + 1].t.tid);
    if (i > 0) snprintf(prev, sizeof prev, "%s", g_pl.q[i - 1].t.tid);
    pthread_mutex_unlock(&g_pl_mx);
    if (next[0]) pre_fill(next);
    if (prev[0]) pre_fill(prev);
    return NULL;
}

static void prefetch_around(long id)
{
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 256 * 1024);
    pthread_create(&th, &at, prefetch_thread, (void *)(intptr_t)id);
    pthread_attr_destroy(&at);
}

/* ---------- API для клиентов (приложение на ПК) ---------- */
typedef struct {
    int fd;
    const char *method, *path, *query;
    const char *body;                 /* application/x-www-form-urlencoded */
} req_t;

static void send_json(int fd, int code, cJSON *o)
{
    char *s = cJSON_PrintUnformatted(o);
    reply(fd, code, "application/json; charset=utf-8", s ? s : "{}", s ? strlen(s) : 2);
    free(s);
    cJSON_Delete(o);
}

static void send_fail(int fd, int code, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "msg", msg);
    send_json(fd, code, o);
}

static void send_ok(int fd, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 1);
    if (msg) cJSON_AddStringToObject(o, "msg", msg);
    send_json(fd, 200, o);
}

/* параметр из строки запроса или тела формы, без пробелов по краям; 0 — нет */
static int prm(const req_t *r, const char *k, char *out, size_t sz)
{
    if (!query_get(r->query, k, out, sz) && !(r->body && query_get(r->body, k, out, sz))) return 0;
    size_t n = strlen(out), s = 0;
    while (n && isspace((unsigned char)out[n - 1])) out[--n] = 0;
    while (out[s] && isspace((unsigned char)out[s])) s++;
    if (s) memmove(out, out + s, n - s + 1);
    return 1;
}

/* ok:true и объект out: собрать ответ и отправить */
static void send_obj(const req_t *r, cJSON *o)
{
    cJSON_AddBoolToObject(o, "ok", 1);
    send_json(r->fd, 200, o);
}

/* служба даёт: POST /queue; prov_ctl — перед командой пульта (cmd — next, prev, play...;
 * to — песня для /play?pos=, иначе -1) */
static void h_queue_post(req_t *r);
static void prov_ctl(const char *cmd, long to);

static void h_now(req_t *r)
{
    cJSON *o;
    char svc[32], v[64];
    if (!player_active()) {
        o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "state", "off");
        send_obj(r, o);
        return;
    }
    pthread_mutex_lock(&g_pl_mx);
    int i = q_idx(g_pl.aud), st = g_pl.state;
    o = ent_json(i >= 0 ? &g_pl.q[i] : NULL, i);
    cJSON_AddStringToObject(o, "state", st == PS_PLAY ? "play" : st == PS_PAUSE ? "pause" : "stop");
    cJSON_AddBoolToObject(o, "wave", i >= 0 && g_pl.q[i].sid[0]);
    cJSON_AddNumberToObject(o, "pos", pl_el());
    if (g_pl.dur > 0) cJSON_ReplaceItemInObject(o, "dur", cJSON_CreateNumber(g_pl.dur));
    cJSON_AddNumberToObject(o, "n", g_pl.n);
    v[0] = 0;
    if (st != PS_STOP && g_pl.rate) snprintf(v, sizeof v, "%u:%u:%u", g_pl.rate, g_pl.bits, g_pl.ch);
    cJSON_AddStringToObject(o, "audio", v);
    cJSON_AddNumberToObject(o, "kbps", st != PS_STOP ? g_pl.kbps : 0);
    cJSON_AddStringToObject(o, "codec", g_pl.codec);
    pthread_mutex_unlock(&g_pl_mx);
    active_service(svc, sizeof svc);
    cJSON_AddStringToObject(o, "svc", svc);
    send_obj(r, o);
}

/* GET: соседи текущей песни в очереди (prev — до неё, ближние в конце; next — после) */
static void h_queue_get(req_t *r)
{
    char v[16];
    int nb = prm(r, "before", v, sizeof v) ? atoi(v) : 5, na = prm(r, "after", v, sizeof v) ? atoi(v) : 10;
    nb = nb < 0 ? 0 : nb > 100 ? 100 : nb;
    na = na < 0 ? 0 : na > 100 ? 100 : na;
    cJSON *o = cJSON_CreateObject();
    cJSON *prev = cJSON_AddArrayToObject(o, "prev"), *next = cJSON_AddArrayToObject(o, "next");
    if (!player_active()) {
        cJSON_AddStringToObject(o, "state", "off");
        cJSON_AddNumberToObject(o, "song", -1);
        cJSON_AddNumberToObject(o, "n", 0);
        cJSON_AddNullToObject(o, "current");
        send_obj(r, o);
        return;
    }
    pthread_mutex_lock(&g_pl_mx);
    int n = g_pl.n, song = q_idx(g_pl.aud), st = g_pl.state;
    int from = song - nb > 0 ? song - nb : 0, to = song + 1 + na < n ? song + 1 + na : n;
    cJSON_AddStringToObject(o, "state", st == PS_PLAY ? "play" : st == PS_PAUSE ? "pause" : "stop");
    cJSON_AddNumberToObject(o, "song", song);
    cJSON_AddNumberToObject(o, "n", n);
    for (int i = from; i < to; i++) {                /* без текущей (song = -1) — начало очереди */
        if (i == song) continue;
        cJSON_AddItemToArray(i < song ? prev : next, ent_json(&g_pl.q[i], i));
    }
    if (song >= 0) cJSON_AddItemToObject(o, "current", ent_json(&g_pl.q[song], song));
    else cJSON_AddNullToObject(o, "current");
    pthread_mutex_unlock(&g_pl_mx);
    send_obj(r, o);
}

/* секунды: 12, 12.5; со знаком (sign) — и -5, +5 */
static int secs_ok(const char *s, int sign)
{
    if (sign && (*s == '-' || *s == '+')) s++;
    if (!isdigit((unsigned char)*s)) return 0;
    while (isdigit((unsigned char)*s)) s++;
    if (*s == '.') { s++; if (!isdigit((unsigned char)*s)) return 0; while (isdigit((unsigned char)*s)) s++; }
    return !*s;
}

/* next | prev | toggle | play [pos] | pause | stop | seek t|d */
static void h_ctl(req_t *r)
{
    const char *c = r->path + 1;
    char v[16], m[120] = "";
    long to = -1;                                    /* play pos */
    double t = 0;
    int rel = 0;
    if (!player_active()) { send_fail(r->fd, 503, CORE_TITLE " не выбрана плеером"); return; }
    if (!strcmp(c, "seek")) {
        /* t — с начала трека, d — от текущего места (+ в адресе — %2B, но и без знака вперёд) */
        if (prm(r, "t", v, sizeof v) && secs_ok(v, 0)) t = strtod(v, NULL);
        else if (prm(r, "d", v, sizeof v) && secs_ok(v, 1)) { t = strtod(v, NULL); rel = 1; }
        else { send_fail(r->fd, 400, "нужно t=<секунды> или d=<±секунды>"); return; }
    } else if (!strcmp(c, "play") && prm(r, "pos", v, sizeof v) && all_digits(v)) {
        to = strtol(v, NULL, 10);
    }
    prov_ctl(c, to);
    pthread_mutex_lock(&g_pl_mx);
    int i = q_idx(g_pl.aud), st = g_pl.state;
    if (!strcmp(c, "next")) {
        if (i >= 0 && i + 1 < g_pl.n) pl_go(i + 1, 0, PS_PLAY);
        else pl_stop();
    } else if (!strcmp(c, "prev")) {
        if (g_pl.n) pl_go(i > 0 ? i - 1 : 0, 0, PS_PLAY);
    } else if (!strcmp(c, "play") && to >= 0) {
        if (to < g_pl.n) pl_go((int)to, 0, PS_PLAY);
        else snprintf(m, sizeof m, "нет песни %ld в очереди", to);
    } else if (!strcmp(c, "play") || (!strcmp(c, "toggle") && st != PS_PLAY)) {
        if (st == PS_PAUSE) {
            g_pl.state = PS_PLAY;
            pthread_cond_broadcast(&g_pl_cv);
            pthread_cond_broadcast(&g_ev_cv);
        } else if (st == PS_STOP) {
            if (g_pl.n) pl_go(i >= 0 ? i : 0, 0, PS_PLAY);
            else snprintf(m, sizeof m, "очередь пуста");
        }
    } else if (!strcmp(c, "pause") || !strcmp(c, "toggle")) {
        if (st == PS_PLAY) {
            g_pl.state = PS_PAUSE;
            pthread_cond_broadcast(&g_pl_cv);
            pthread_cond_broadcast(&g_ev_cv);
        }
    } else if (!strcmp(c, "stop")) {
        pl_stop();
    } else if (st == PS_STOP || i < 0) {             /* seek */
        snprintf(m, sizeof m, "ничего не играет");
    } else {
        if (rel) t += pl_el();
        if (t < 0) t = 0;
        if (g_pl.dur > 0 && t > g_pl.dur - 1) t = g_pl.dur > 1 ? g_pl.dur - 1 : 0;
        if (g_pl.cur == g_pl.aud) {                  /* плеер в этом треке: перемотать на месте */
            g_pl.seek = t;
            g_pl.s0 = t;
            g_pl.w0 = W_NONE;
            pthread_cond_broadcast(&g_pl_cv);
            pthread_cond_broadcast(&g_ev_cv);
        } else {
            pl_go(i, t, st);
        }
    }
    pthread_mutex_unlock(&g_pl_mx);
    if (m[0]) send_fail(r->fd, 400, m);
    else send_ok(r->fd, NULL);
}

static int is_loopback(int fd);

/* POST, только с платы: /etc/rc.pure/S95<svc> убрал g_active_f (Фокс включает другой плеер) —
 * остановиться и закрыть ALSA; ответ, когда устройство свободно. Без CORE_ACTIVE не нужен:
 * процесс просто завершают */
MAYBE_UNUSED static void h_output(req_t *r)
{
    if (!is_loopback(r->fd)) { send_fail(r->fd, 403, "только с платы"); return; }
    if (player_active()) { send_ok(r->fd, "on"); return; }
    pthread_mutex_lock(&g_pl_mx);
    if (g_pl.state != PS_STOP) pl_stop();
    for (int i = 0; i < 50 && !g_pl.idle; i++) cond_wait_ms(&g_pl_cv, &g_pl_mx, 100);
    int idle = g_pl.idle;
    pthread_mutex_unlock(&g_pl_mx);
    if (idle) send_ok(r->fd, "off");
    else send_fail(r->fd, 503, "ALSA ещё занят");
}

/* адреса API: таблицу задаёт служба (core_run), /queue разбирает сервер */
typedef struct { const char *path; void (*fn)(req_t *); const char *help; } route_t;
static const route_t *g_rt;
static size_t g_rt_n;

static void h_index(req_t *r)
{
    cJSON *o = cJSON_CreateObject(), *e;
    cJSON_AddStringToObject(o, "name", CORE_NAME);
    cJSON_AddStringToObject(o, "version", CORE_VERSION);
    e = cJSON_AddObjectToObject(o, "endpoints");
    for (size_t i = 0; i < g_rt_n; i++)
        if (strcmp(g_rt[i].path, "/")) cJSON_AddStringToObject(e, g_rt[i].path, g_rt[i].help);
    send_obj(r, o);
}

static void serve_client_api(req_t *r)
{
    if (strcmp(r->method, "GET") && strcmp(r->method, "POST")) { send_fail(r->fd, 405, "GET или POST"); return; }
    if (!strcmp(r->path, "/queue")) {
        if (!strcmp(r->method, "POST")) h_queue_post(r);
        else h_queue_get(r);
        return;
    }
    for (size_t i = 0; i < g_rt_n; i++)
        if (g_rt[i].fn && !strcmp(r->path, g_rt[i].path)) { g_rt[i].fn(r); return; }
    send_fail(r->fd, 404, "нет такого адреса, список — GET /");
}

/* ---------- HTTP-сервер ---------- */
static int is_loopback(int fd)
{
    struct sockaddr_in a;
    socklen_t l = sizeof a;
    if (getpeername(fd, (struct sockaddr *)&a, &l) || a.sin_family != AF_INET) return 0;
    return (ntohl(a.sin_addr.s_addr) >> 24) == 127;
}

static void *client_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char req[16384];
    char *body = NULL;
    size_t n = 0;
    char *hend = NULL;
    struct timeval tv = { 15, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (n + 1 < sizeof req) {
        ssize_t r = recv(fd, req + n, sizeof req - 1 - n, 0);
        if (r <= 0) goto out;
        n += (size_t)r;
        req[n] = 0;
        if ((hend = strstr(req, "\r\n\r\n"))) break;
    }
    if (!hend) goto out;
    *hend = 0;
    char *bodyp = hend + 4;
    size_t have = n - (size_t)(bodyp - req);

    char method[8] = "", target[8192] = "";
    if (sscanf(req, "%7s %8191s", method, target) != 2) goto out;
    long clen = 0;
    for (char *l = strstr(req, "\r\n"); l; l = strstr(l + 2, "\r\n")) {
        char *h = l + 2;
        if (!strncasecmp(h, "Content-Length:", 15)) clen = strtol(h + 15, NULL, 10);
    }
    char *query = strchr(target, '?');
    if (query) *query++ = 0;
    logm(1, "%s %s%s%s", method, target, query ? "?" : "", query ? query : "");

    if (!strcmp(method, "POST") && clen > 0) {
        if (clen > 1024 * 1024) { send_fail(fd, 400, "слишком большое тело"); goto out; }
        body = malloc((size_t)clen + 1);
        if (!body) goto out;
        size_t got = have > (size_t)clen ? (size_t)clen : have;
        memcpy(body, bodyp, got);
        while (got < (size_t)clen) {
            ssize_t r = recv(fd, body + got, (size_t)clen - got, 0);
            if (r <= 0) break;
            got += (size_t)r;
        }
        body[got] = 0;
    }
    req_t rq = { fd, method, target, query, body };
    serve_client_api(&rq);
out:
    free(body);
    shutdown(fd, SHUT_RDWR);
    close(fd);
    __sync_fetch_and_sub(&g_clients, 1);
    return NULL;
}


/* сервер API и плеер; watch — поток службы, что следит за сменой песни (NULL — свой: соседей
 * в память). Возвращается только при ошибке */
static void *core_watch(void *arg)
{
    (void)arg;
    long seen = -2;
    pthread_mutex_lock(&g_pl_mx);
    for (;;) {
        long id = g_pl.aud;
        if (id != seen) {
            seen = id;
            if (q_idx(id) >= 0) {
                pthread_mutex_unlock(&g_pl_mx);
                prefetch_around(id);
                pthread_mutex_lock(&g_pl_mx);
            }
            continue;
        }
        cond_wait_ms(&g_ev_cv, &g_pl_mx, 5000);
    }
    return NULL;
}

static int core_run(const route_t *routes, size_t nroutes, void *(*watch)(void *))
{
    g_rt = routes;
    g_rt_n = nroutes;
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stderr, NULL, _IOLBF, 0);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    share_init();
    g_active_f[0] = 0;
    if (CORE_ACTIVE) snprintf(g_active_f, sizeof g_active_f, "%s/active", g_cover_d);
    cond_init(&g_pl_cv);
    cond_init(&g_ev_cv);

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)g_port) };
    if (inet_pton(AF_INET, g_listen, &a.sin_addr) != 1) { fprintf(stderr, "bad -l\n"); return 1; }
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 16)) {
        perror(CORE_NAME ": bind");
        return 1;
    }
    mkdir(g_cover_d, 0755);

    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 512 * 1024);
    pthread_t th;
    g_src_idle = src_idle;
    if (pthread_create(&th, &at, player_thread, NULL)) { logm(0, "плеер не запущен"); return 1; }
    if (pthread_create(&th, &at, watch ? watch : core_watch, NULL)) logm(0, "сторож песен не запущен");
    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) { if (errno == EINTR) continue; usleep(100000); continue; }
        if (g_clients >= MAX_CLIENTS) { reply_json_err(fd, 503, "busy"); close(fd); continue; }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        __sync_fetch_and_add(&g_clients, 1);
        pthread_t th;
        if (pthread_create(&th, &at, client_thread, (void *)(intptr_t)fd)) {
            __sync_fetch_and_sub(&g_clients, 1);
            close(fd);
        }
    }
}
