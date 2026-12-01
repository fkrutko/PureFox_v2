/*
 * ymusicd — Яндекс Музыка для PureFox (из DigiFox): API для приложения на ПК и свой плеер.
 *
 * HTTP на 0.0.0.0:6601. Ответы — JSON с "ok": true|false (при false — "msg" и код 4xx/5xx).
 * Параметры — в строке запроса или в теле POST (application/x-www-form-urlencoded).
 * Обложки — https-ссылки 400x400, длительности — в секундах. Полный список: GET /
 *
 *   Вход:     GET /status · POST /login token= · POST /logout · POST /quality q=lossless|hq|nq
 *   Музыка:   GET /home · /likes · /search?q= · /album?id= · /artist?id= · /playlist?uid=&kind=
 *   Очередь:  POST /queue ids=id[:альбом],...&start=N[&append=1] · POST /wave seed=
 *             GET /queue?before=5&after=10 · GET /now
 *   Пульт:    /next /prev /toggle /play[?pos=N] /pause /stop /seek?t=|d= · POST /like /dislike id=&a=
 *   Плата:    POST /output — только с 127.0.0.1, от S95ymusic: Фокс включает другой плеер
 *
 * Плеер. Ссылка на файл трека — из /get-file-info (подпись HMAC-SHA256 ключом десктопного
 * приложения), файл в транспорте encraw расшифровывается на лету (AES-128-CTR, ключ из ответа,
 * счётчик с нуля) в окно в памяти; перемотка — запрос к CDN с нужного места, обрыв — докачка.
 * FLAC (и FLAC в MP4 — flac-mp4, свой разбор боксов) декодирует libFLAC, MP3 — libmad
 * (24 бита, задержка и добивка LAME — как в MPD).
 * Вывод — в ALSA "default" (/etc/asound.conf — выход, выбранный в Фоксе) без громкости и
 * пересчёта частоты: сэмпл как есть, при нужде в более широком контейнере. Следующий трек того
 * же формата идёт без паузы; начала соседних треков очереди заранее в памяти. Поток ALSA не
 * останавливается ни на паузе, ни при перемотке и смене трека (иначе на I2S гаснут такты и ЦАП
 * потом секунду-другую молчит): несыгранное забирается назад, пустоту заполняет тишина.
 * Каждая песня — в историю прослушиваний (/plays в начале и в конце). «Моя волна» — как
 * десктопное приложение: trackStarted сразу, skip и trackFinished — телом следующего /tracks;
 * на пропуск вперёд (и когда до конца очереди меньше 3 треков) — свежая партия вместо
 * невыслушанного волны.
 *
 * Играет, только когда Яндекс Музыка — плеер Фокса (есть /tmp/ymusic/active, его ставит и убирает
 * /etc/rc.pure/S95ymusic). Иначе /queue и /wave переключают Фокс на неё через handle_service.php,
 * как кнопка «Яндекс Музыка» на главной.
 *
 * Плеер, декодеры, вывод в ALSA и HTTP-сервер — общие с zvukd: ../stream-core/player.c.
 *
 * Сборка:  cc -O2 -I../stream-core -o ymusicd ymusicd.c ../stream-core/cJSON.c
 *              -lcurl -lcrypto -lasound -lFLAC -lmad -lsoxr -lm -lpthread
 * GPL-2.0+, перенесено из DigiFox (github.com/DrModd/DigiFox).
 */
#define YM_VERSION      "2.0"
#define SIGN_KEY        "kzqU4XhfCaY6B6JTHODeq5"            /* ключ десктопного клиента */
#define DESKTOP_CLIENT  "YandexMusicDesktopAppWindows/5.95.0" /* к нему привязан ключ */
#define ANDROID_CLIENT  "YandexMusicAndroid/24023621"
#define USER_AGENT      "PureFox-ymusicd/" YM_VERSION
#define WAVE_LOW        3                                     /* подкачка, если осталось < 3 */
#define COVER_SIZE      "400x400"
#define OAUTH_URL       "https://oauth.yandex.ru/authorize?response_type=token&client_id=23cabbbdc6cd418abb4b39c32c41195d"

/* общий плеер: ../stream-core/player.c */
#define CORE_NAME       "ymusicd"
#define CORE_VERSION    YM_VERSION
#define CORE_TITLE      "Яндекс Музыка"
#define CORE_SVC        "ymusic"
#define CORE_PORT       6601
#define CORE_DIR        "/var/lib/ymusic"
#define CORE_TMP        "/tmp/ymusic"
#define CORE_ACTIVE     1
#include "player.c"

/* ---------- настройки Яндекса ---------- */
static const char *g_api       = "https://api.music.yandex.net";
static const char *g_transport = "encraw";
static pthread_mutex_t g_wave_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *get_quality(char *buf, size_t sz)
{
    read_small_file(g_qual_f, buf, sz);
    if (strcmp(buf, "hq") && strcmp(buf, "nq")) strcpy(buf, "lossless");
    return buf;
}

/* ---------- запросы к API ---------- */
static struct curl_slist *api_headers(const char *client, const char *ctype)
{
    char tok[512], h[600];
    struct curl_slist *hs = NULL;
    get_token(tok, sizeof tok);
    if (tok[0]) {
        snprintf(h, sizeof h, "Authorization: OAuth %s", tok);
        hs = curl_slist_append(hs, h);
    }
    snprintf(h, sizeof h, "X-Yandex-Music-Client: %s", client);
    hs = curl_slist_append(hs, h);
    hs = curl_slist_append(hs, "Accept-Language: ru");
    hs = curl_slist_append(hs, "Accept: application/json");
    if (ctype && *ctype) {
        snprintf(h, sizeof h, "Content-Type: %s", ctype);
        hs = curl_slist_append(hs, h);
    }
    hs = curl_slist_append(hs, "Expect:");
    return hs;
}

/* method: "GET"/"POST"; path_q начинается с "/" */
static int api_call(const char *method, const char *path_q, const char *client,
                    const char *ctype, const char *body, size_t blen, buf_t *out, long *status)
{
    char url[8800];
    snprintf(url, sizeof url, "%s%s", g_api, path_q);
    CURL *c = curl_easy_init();
    if (!c) return -1;
    struct curl_slist *hs = api_headers(client, ctype);
    curl_easy_setopt(c, CURLOPT_SHARE, g_share);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hs);
    curl_easy_setopt(c, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb_mem);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 25L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    if (!strcmp(method, "POST")) {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body ? body : "");
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)(body ? blen : 0));
    }
    CURLcode rc = curl_easy_perform(c);
    *status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, status);
    double tt = 0;
    long nc = 0;
    curl_easy_getinfo(c, CURLINFO_TOTAL_TIME, &tt);
    curl_easy_getinfo(c, CURLINFO_NUM_CONNECTS, &nc);
    curl_slist_free_all(hs);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) {
        /* libcurl собран без текстов ошибок — без номера не понять, что случилось */
        logm(0, "API %s %s: %s (curl %d)", method, path_q, curl_easy_strerror(rc), (int)rc);
        return -1;
    }
    logm(1, "API %s %s -> %ld (%zu B, %.3f с%s)", method, path_q, *status, out->n, tt, nc ? ", новое соединение" : "");
    return 0;
}

static cJSON *api_json(const char *method, const char *path_q, const char *client, const char *jbody)
{
    buf_t b = {0};
    long st = 0;
    cJSON *j = NULL;
    if (api_call(method, path_q, client, jbody ? "application/json" : NULL,
                 jbody, jbody ? strlen(jbody) : 0, &b, &st) == 0) {
        if (b.p) j = cJSON_Parse(b.p);
        if (!j) logm(0, "API %s %s -> HTTP %ld, не JSON (%zu Б): %.120s", method, path_q, st, b.n, b.p ? b.p : "");
    }
    if (j && st >= 400) logm(0, "API %s %s -> HTTP %ld", method, path_q, st);
    free(b.p);
    return j;
}


static int b64(const unsigned char *in, int n, char *out, size_t sz)
{
    if ((size_t)(4 * ((n + 2) / 3) + 1) > sz) return -1;
    return EVP_EncodeBlock((unsigned char *)out, in, n);
}

static int file_info(const char *tid, finfo_t *fi, char *err, size_t esz)
{
    char qbuf[16];
    const char *q = get_quality(qbuf, sizeof qbuf);
    time_t now = time(NULL);

    if (cache_get(tid, q, INFO_TTL, fi)) return 0;

    /* lossless без MP4 у Яндекса почти нет: flac-mp4 разбирает m4_open; AAC плееру не по зубам */
    const char *codecs = !strcmp(q, "lossless") ? "flac,flac-mp4,mp3" : "mp3";
    char codecs_nc[32], msg[256], sig[64];
    size_t j = 0;
    for (const char *p = codecs; *p && j + 1 < sizeof codecs_nc; p++)
        if (*p != ',') codecs_nc[j++] = *p;
    codecs_nc[j] = 0;

    long ts = (long)now;
    snprintf(msg, sizeof msg, "%ld%s%s%s%s", ts, tid, q, codecs_nc, g_transport);
    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int ml = 0;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    HMAC(EVP_sha256(), SIGN_KEY, (int)strlen(SIGN_KEY), (unsigned char *)msg, strlen(msg), mac, &ml);
#pragma GCC diagnostic pop
    int sl = b64(mac, (int)ml, sig, sizeof sig);
    if (sl > 0 && sig[sl - 1] == '=') sig[sl - 1] = 0;  /* как в официальном клиенте: без последнего символа */

    char *esig = url_esc(sig);
    char path[512];
    snprintf(path, sizeof path, "/get-file-info?ts=%ld&trackId=%s&quality=%s&codecs=%s&transports=%s&sign=%s",
             ts, tid, q, codecs, g_transport, esig);
    free(esig);

    cJSON *r = api_json("GET", path, DESKTOP_CLIENT, NULL);
    if (!r) { snprintf(err, esz, "нет ответа от API"); goto stale; }
    cJSON *di = cJSON_GetObjectItem(cJSON_GetObjectItem(r, "result"), "downloadInfo");
    const char *url = cJSON_GetStringValue(cJSON_GetObjectItem(di, "url"));
    if (!url) {
        cJSON *urls = cJSON_GetObjectItem(di, "urls");
        url = cJSON_GetStringValue(cJSON_GetArrayItem(urls, 0));
    }
    if (!url) {
        const char *m = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "error"), "message"));
        const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "error"), "name"));
        snprintf(err, esz, "get-file-info: %s", m ? m : n ? n : "нет ссылки (подписка? токен?)");
        cJSON_Delete(r);
        goto stale;
    }
    memset(fi, 0, sizeof *fi);
    snprintf(fi->tid, sizeof fi->tid, "%s", tid);
    snprintf(fi->quality, sizeof fi->quality, "%s", q);
    snprintf(fi->url, sizeof fi->url, "%s", url);
    const char *s;
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(di, "codec"))))     snprintf(fi->codec, sizeof fi->codec, "%s", s);
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(di, "transport")))) snprintf(fi->transport, sizeof fi->transport, "%s", s);
    if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(di, "key"))))       snprintf(fi->key, sizeof fi->key, "%s", s);
    fi->t = now;
    cJSON_Delete(r);
    logm(1, "трек %s: %s %s%s", tid, fi->codec, fi->transport, fi->key[0] ? " (шифр)" : "");
    cache_put(fi);
    return 0;

stale:
    if (!cache_get(tid, q, -1, fi)) return -1;
    logm(0, "трек %s: %s — пробую прежнюю ссылку", tid, err);
    return 0;
}

/* обложка: "avatars.yandex.net/.../%%" -> "https://avatars.yandex.net/.../400x400" */
static void img(const char *uri, char *out, size_t sz)
{
    out[0] = 0;
    if (!uri || !*uri) return;
    const char *pre = strncmp(uri, "http", 4) ? "https://" : "";
    const char *pp = strstr(uri, "%%");
    if (pp) snprintf(out, sz, "%s%.*s%s%s", pre, (int)(pp - uri), uri, COVER_SIZE, pp + 2);
    else snprintf(out, sz, "%s%s", pre, uri);
}

static void names(cJSON *arr, char *out, size_t sz)
{
    out[0] = 0;
    cJSON *a;
    cJSON_ArrayForEach(a, arr) {
        const char *n = jstr(a, "name");
        if (!n || !*n) continue;
        size_t l = strlen(out);
        snprintf(out + l, sz - l, "%s%s", l ? ", " : "", n);
    }
}

static int track_fields(cJSON *t, qtrack_t *q)
{
    memset(q, 0, sizeof *q);
    jtxt(cJSON_GetObjectItem(t, "id"), q->tid, sizeof q->tid);
    if (!q->tid[0]) return -1;
    cJSON *alb = cJSON_GetArrayItem(cJSON_GetObjectItem(t, "albums"), 0);
    jtxt(cJSON_GetObjectItem(alb, "id"), q->aid, sizeof q->aid);
    const char *ti = jstr(t, "title"), *ver = jstr(t, "version"), *al = jstr(alb, "title");
    if (ver && *ver) snprintf(q->title, sizeof q->title, "%s (%s)", ti ? ti : "", ver);
    else snprintf(q->title, sizeof q->title, "%s", ti ? ti : "");
    names(cJSON_GetObjectItem(t, "artists"), q->artist, sizeof q->artist);
    snprintf(q->album, sizeof q->album, "%s", al ? al : "");
    const char *cu = jstr(t, "coverUri");
    img(cu ? cu : jstr(alb, "coverUri"), q->cover, sizeof q->cover);
    cJSON *d = cJSON_GetObjectItem(t, "durationMs");
    q->dur = cJSON_IsNumber(d) ? d->valuedouble / 1000 : 0;
    q->ok = !cJSON_IsFalse(cJSON_GetObjectItem(t, "available")) && all_digits(q->tid) &&
            (!q->aid[0] || all_digits(q->aid));
    return 0;
}
/* ---------- запросы к Яндексу для клиентов ---------- */
#define FORM "application/x-www-form-urlencoded"

/* result из ответа API; NULL — ошибка, текст в err. *root удаляет вызывающий (может быть NULL) */
static cJSON *ym(const char *method, const char *path_q, const char *ctype, const char *body,
                 cJSON **root, char *err, size_t esz)
{
    *root = NULL;
    buf_t b = {0};
    long st = 0;
    if (api_call(method, path_q, ANDROID_CLIENT, ctype, body, body ? strlen(body) : 0, &b, &st)) {
        free(b.p);
        snprintf(err, esz, "нет связи с api.music.yandex.net");
        return NULL;
    }
    cJSON *j = b.p ? cJSON_Parse(b.p) : NULL;
    free(b.p);
    if (!j) { snprintf(err, esz, "Яндекс: непонятный ответ (HTTP %ld)", st); return NULL; }
    *root = j;
    cJSON *e = cJSON_GetObjectItem(j, "error");
    if (e) {
        const char *n = jstr(e, "name"), *m = cJSON_IsString(e) ? e->valuestring : jstr(e, "message");
        if (n && !strcmp(n, "session-expired")) m = "токен недействителен — войдите заново";
        snprintf(err, esz, "Яндекс: %s", m ? m : n ? n : "ошибка");
        return NULL;
    }
    cJSON *r = cJSON_GetObjectItem(j, "result");
    if (!r) snprintf(err, esz, "Яндекс: пустой ответ (HTTP %ld)", st);
    return r;
}

/* треки по списку "id" или "id:альбом", пачками по 200 */
static int tracks_by_ids(char (*ids)[64], int n, qlist_t *l, char *err, size_t esz)
{
    for (int i = 0; i < n; i += 200) {
        buf_t b = {0};
        bput(&b, "with-positions=false&track-ids=");
        for (int j = i; j < n && j < i + 200; j++) {
            if (j > i) bput(&b, "%2C");
            bput_esc(&b, ids[j]);
        }
        cJSON *root, *r = ym("POST", "/tracks", FORM, b.p, &root, err, esz);
        free(b.p);
        if (r) ql_arr(l, r);
        cJSON_Delete(root);
        if (!r) return -1;
    }
    return 0;
}

/* uid владельца токена (кэш по токену); -1 — нет токена, -2 — Яндекс не ответил */
static char g_uid[32], g_uid_tok[512];

static void uid_store(const char *tok, const char *uid)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_uid_tok, sizeof g_uid_tok, "%s", tok);
    snprintf(g_uid, sizeof g_uid, "%s", uid);
    pthread_mutex_unlock(&g_lock);
}

static int get_uid(char *uid, size_t sz, char *err, size_t esz)
{
    char tok[512];
    get_token(tok, sizeof tok);
    if (!tok[0]) { snprintf(err, esz, "нужно войти в Яндекс (POST /login)"); return -1; }
    pthread_mutex_lock(&g_lock);
    int hit = g_uid[0] && !strcmp(tok, g_uid_tok);
    if (hit) snprintf(uid, sz, "%s", g_uid);
    pthread_mutex_unlock(&g_lock);
    if (hit) return 0;
    cJSON *root, *r = ym("GET", "/account/status", NULL, NULL, &root, err, esz);
    jtxt(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "account"), "uid"), uid, sz);
    cJSON_Delete(root);
    if (!uid[0]) {
        if (r) snprintf(err, esz, "Яндекс не вернул пользователя — войдите заново");
        return -2;
    }
    uid_store(tok, uid);
    return 0;
}

static cJSON *pl_json(cJSON *p)
{
    cJSON *o = cJSON_CreateObject(), *own = cJSON_GetObjectItem(p, "owner"), *cv = cJSON_GetObjectItem(p, "cover");
    char s[512];
    const char *t;
    jtxt(cJSON_GetObjectItem(p, "uid"), s, sizeof s);
    if (!s[0]) jtxt(cJSON_GetObjectItem(own, "uid"), s, sizeof s);
    cJSON_AddStringToObject(o, "uid", s);
    jtxt(cJSON_GetObjectItem(p, "kind"), s, sizeof s);
    cJSON_AddStringToObject(o, "kind", s);
    cJSON_AddStringToObject(o, "title", (t = jstr(p, "title")) ? t : "");
    double n = cJSON_GetNumberValue(cJSON_GetObjectItem(p, "trackCount"));
    cJSON_AddNumberToObject(o, "n", n > 0 ? n : 0);
    t = jstr(own, "name");
    cJSON_AddStringToObject(o, "owner", t ? t : (t = jstr(own, "login")) ? t : "");
    t = jstr(cv, "uri");
    if (!t) t = cJSON_GetStringValue(cJSON_GetArrayItem(cJSON_GetObjectItem(cv, "itemsUri"), 0));
    if (!t) t = jstr(p, "ogImage");
    img(t, s, sizeof s);
    cJSON_AddStringToObject(o, "cover", s);
    return o;
}

static cJSON *alb_json(cJSON *a)
{
    cJSON *o = cJSON_CreateObject();
    char s[512];
    const char *t = jstr(a, "title"), *v = jstr(a, "version");
    jtxt(cJSON_GetObjectItem(a, "id"), s, sizeof s);
    cJSON_AddStringToObject(o, "id", s);
    if (v && *v) snprintf(s, sizeof s, "%s (%s)", t ? t : "", v);
    else snprintf(s, sizeof s, "%s", t ? t : "");
    cJSON_AddStringToObject(o, "title", s);
    names(cJSON_GetObjectItem(a, "artists"), s, sizeof s);
    cJSON_AddStringToObject(o, "artist", s);
    double y = cJSON_GetNumberValue(cJSON_GetObjectItem(a, "year"));
    cJSON_AddNumberToObject(o, "year", y > 0 ? y : 0);
    img(jstr(a, "coverUri"), s, sizeof s);
    cJSON_AddStringToObject(o, "cover", s);
    double n = cJSON_GetNumberValue(cJSON_GetObjectItem(a, "trackCount"));
    cJSON_AddNumberToObject(o, "n", n > 0 ? n : 0);
    return o;
}

static cJSON *art_json(cJSON *a)
{
    cJSON *o = cJSON_CreateObject();
    char s[512];
    const char *t = jstr(a, "name"), *c = jstr(cJSON_GetObjectItem(a, "cover"), "uri");
    jtxt(cJSON_GetObjectItem(a, "id"), s, sizeof s);
    cJSON_AddStringToObject(o, "id", s);
    cJSON_AddStringToObject(o, "name", t ? t : "");
    img(c ? c : jstr(a, "ogImage"), s, sizeof s);
    cJSON_AddStringToObject(o, "cover", s);
    return o;
}

/* первые max элементов массива через f */
static cJSON *map_json(cJSON *arr, cJSON *(*f)(cJSON *), int max)
{
    cJSON *a = cJSON_CreateArray(), *it;
    int i = 0;
    cJSON_ArrayForEach(it, arr) {
        if (max && i++ >= max) break;
        cJSON_AddItemToArray(a, f(it));
    }
    return a;
}

/* ---------- Моя волна ---------- */
/* Как десктопное приложение (5.124): trackStarted — сразу в /feedback/; skip и trackFinished
 * копятся и уходят телом следующего /tracks (queue там — ушедший и текущий), а при уходе из
 * волны — в /rotor/sessions/feedbacks/. /tracks — на каждый пропуск вперёд и когда до конца
 * очереди меньше WAVE_LOW; присланная партия заменяет невыслушанное волны после текущей.
 * Каждая песня (и не из волны) — в историю: /plays в начале и в конце, с одним playId. */
#define WAVE_HIST       100
#define WAVE_KEEP       100                                   /* сыгранного в очереди после чистки */
#define WAVE_KEEP_MAX   300                                   /* чистка, когда сыграно больше */
#define WAVE_FROM       "desktop-wave_landing_screen-my_wave-radio-default"
#define PLAY_FROM       "desktop-wave_landing_screen-wheel-default"   /* так приложение — альбом */

enum { WV_NONE, WV_FWD, WV_BACK, WV_DISLIKE };       /* как ушли с трека через наш API */

/* песня, что звучит, — для /plays и отзывов волны */
typedef struct {
    qtrack_t t;                                      /* t.tid пусто — ничего */
    char sid[160], batch[160], seed[160];            /* sid пусто — не из волны */
    char pid[40], start[40];                         /* playId; когда началась */
    double dur;
} play_t;

/* что звучит и что сыграно в волне — под g_wv_mx */
static struct {
    long songid;                                     /* что звучит — по сторожу */
    double pos, pos_t;                               /* её место при последнем событии и когда */
    int playing;
    char hist[WAVE_HIST][80];                        /* id[:альбом], старые первыми */
    int hn;
    play_t cur;
    int mark;                                        /* WV_*: ушли с cur через API */
    double mark_played, mark_t;
    cJSON *pend;                                     /* отложенные skip / trackFinished */
    char pend_sid[160], pend_seed[160];              /* их сессия и сид */
} g_wv = { .songid = -2 };
static pthread_mutex_t g_wv_mx = PTHREAD_MUTEX_INITIALIZER;

/* подкачка: queue и отложенные отзывы — в /tracks, партия — в очередь после after */
typedef struct {
    char sid[160], seed[160];
    char queue[2][80];
    int qn;
    cJSON *fb;                                       /* NULL — без feedbacks */
    long after;
    char hist[WAVE_HIST][80];
    int hn;
} wave_t;

/* трек tid среди id[:альбом] */
static int id_in(char (*v)[80], int n, const char *tid)
{
    size_t l = strlen(tid);
    for (int i = 0; i < n; i++)
        if (!strncmp(v[i], tid, l) && (v[i][l] == 0 || v[i][l] == ':')) return 1;
    return 0;
}

/* id[:альбом] — так треки в rotor */
static void track_ref(const qtrack_t *t, char *b, size_t sz)
{
    snprintf(b, sz, "%s%s%s", t->tid, t->aid[0] ? ":" : "", t->aid);
}

static void new_uuid(char *b, size_t sz)
{
    unsigned char r[16];
    if (RAND_bytes(r, sizeof r) != 1)
        for (size_t i = 0; i < sizeof r; i++) r[i] = (unsigned char)rand();
    r[6] = (r[6] & 0x0f) | 0x40;
    r[8] = (r[8] & 0x3f) | 0x80;
    snprintf(b, sz, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

static double ms3(double s)
{
    return (long long)(s * 1000) / 1000.0;
}

/* отзыв волны; played < 0 — без totalPlayedSeconds, len <= 0 — без trackLengthSeconds,
 * без id — radioStarted (у него from ещё и в event) */
static cJSON *fb_event(const char *batch, const char *type, const char *id, double played, double len)
{
    char ts[40];
    iso_now(ts, sizeof ts);
    cJSON *o = cJSON_CreateObject(), *ev = cJSON_AddObjectToObject(o, "event");
    cJSON_AddStringToObject(ev, "type", type);
    cJSON_AddStringToObject(ev, "timestamp", ts);
    if (id && id[0]) cJSON_AddStringToObject(ev, "trackId", id);
    else cJSON_AddStringToObject(ev, "from", WAVE_FROM);
    if (played >= 0) cJSON_AddNumberToObject(ev, "totalPlayedSeconds", ms3(played));
    if (len > 0) cJSON_AddNumberToObject(ev, "trackLengthSeconds", len);
    if (batch && batch[0]) cJSON_AddStringToObject(o, "batchId", batch);
    cJSON_AddStringToObject(o, "from", WAVE_FROM);
    return o;
}

/* отзыв в сессию волны сразу: radioStarted, trackStarted, like, dislike */
static void rotor_feedback(const char *sid, const char *batch, const char *type, const char *id,
                           double played, double len)
{
    char path[256];
    cJSON *o = fb_event(batch, type, id, played, len);
    char *body = cJSON_PrintUnformatted(o);
    char *esid = url_esc(sid);
    snprintf(path, sizeof path, "/rotor/session/%s/feedback/", esid);
    cJSON_Delete(api_json("POST", path, ANDROID_CLIENT, body));
    if (played >= 0) logm(1, "волна: %s %s (%.0f с)", type, id ? id : "", played);
    else logm(1, "волна: %s %s", type, id ? id : "");
    free(esid); free(body); cJSON_Delete(o);
}

/* отложенные отзывы — в sess (массив sessions для /rotor/sessions/feedbacks/); под g_wv_mx */
static void pend_take(cJSON **sess)
{
    if (!g_wv.pend) return;
    if (!*sess) *sess = cJSON_CreateArray();
    cJSON *s = cJSON_CreateObject();
    cJSON_AddStringToObject(s, "sessionId", g_wv.pend_sid);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(s, "seeds"),
                         cJSON_CreateString(g_wv.pend_seed[0] ? g_wv.pend_seed : "user:onyourwave"));
    cJSON_AddItemToObject(s, "feedbacks", g_wv.pend);
    cJSON_AddItemToArray(*sess, s);
    g_wv.pend = NULL;
}

/* отзыв о треке сессии sid — в отложенные; отложенные другой сессии — в sess; под g_wv_mx */
static void pend_add(const char *sid, const char *seed, cJSON *fb, cJSON **sess)
{
    if (g_wv.pend && strcmp(g_wv.pend_sid, sid)) pend_take(sess);
    if (!g_wv.pend) {
        g_wv.pend = cJSON_CreateArray();
        snprintf(g_wv.pend_sid, sizeof g_wv.pend_sid, "%s", sid);
        snprintf(g_wv.pend_seed, sizeof g_wv.pend_seed, "%s", seed);
    }
    cJSON_AddItemToArray(g_wv.pend, fb);
}

/* ушли из волны: отложенные — разом, как приложение при остановке */
static void rotor_flush(cJSON *sess)
{
    if (!sess) return;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "sessions", sess);
    char *body = cJSON_PrintUnformatted(o);
    cJSON_Delete(api_json("POST", "/rotor/sessions/feedbacks/", ANDROID_CLIENT, body));
    logm(1, "волна: отзывы при уходе (%d сесс.)", cJSON_GetArraySize(sess));
    free(body);
    cJSON_Delete(o);
}

/* в историю прослушиваний: начало (reason NULL) или конец песни */
static void plays_send(const play_t *p, double total, double endpos, const char *reason)
{
    char ts[40], path[120];
    iso_now(ts, sizeof ts);
    int wave = p->sid[0];
    cJSON *o = cJSON_CreateObject(), *pl = cJSON_CreateObject();
    cJSON_AddItemToArray(cJSON_AddArrayToObject(o, "plays"), pl);
    cJSON_AddStringToObject(pl, "playId", p->pid);
    cJSON_AddStringToObject(pl, "from", wave ? WAVE_FROM : PLAY_FROM);
    cJSON_AddNumberToObject(pl, "totalPlayedSeconds", ms3(total));
    cJSON_AddNumberToObject(pl, "endPositionSeconds", ms3(endpos));
    if (p->dur > 0) cJSON_AddNumberToObject(pl, "trackLengthSeconds", ms3(p->dur));
    cJSON_AddStringToObject(pl, "timestamp", ts);
    if (p->t.aid[0]) cJSON_AddStringToObject(pl, "albumId", p->t.aid);
    cJSON_AddStringToObject(pl, "context", wave ? "radio" : "album");
    cJSON_AddStringToObject(pl, "contextItem", wave ? (p->seed[0] ? p->seed : "user:onyourwave") : p->t.aid);
    cJSON_AddStringToObject(pl, "trackId", p->t.tid);
    if (wave) {
        cJSON_AddStringToObject(pl, "radioSessionId", p->sid);
        cJSON_AddStringToObject(pl, "batchId", p->batch);
    }
    cJSON_AddBoolToObject(pl, "fromCache", 0);
    cJSON_AddBoolToObject(pl, "isRestored", 0);
    cJSON_AddBoolToObject(pl, "isFromAutoflow", 0);
    cJSON_AddBoolToObject(pl, "isFromPumpkin", 0);
    cJSON_AddBoolToObject(pl, "seek", 0);
    cJSON_AddBoolToObject(pl, "pause", 0);
    cJSON_AddBoolToObject(pl, "isRepeated", 0);
    if (reason) {
        cJSON_AddStringToObject(pl, "startTimestamp", p->start);
        cJSON_AddStringToObject(pl, "maxPlayerStage", "play");
        cJSON_AddStringToObject(pl, "changeReason", reason);
    }
    char *body = cJSON_PrintUnformatted(o);
    char *ets = url_esc(ts);
    snprintf(path, sizeof path, "/plays?clientNow=%s", ets);
    cJSON_Delete(api_json("POST", path, ANDROID_CLIENT, body));
    if (reason) logm(1, "история: %s %s (%.0f с)", p->t.tid, reason, total);
    else logm(1, "история: %s начало", p->t.tid);
    free(ets); free(body); cJSON_Delete(o);
}

/* тело /rotor/session/new — как у приложения */
static char *wave_new_body(const char *seed)
{
    cJSON *b = cJSON_CreateObject();
    cJSON_AddItemToArray(cJSON_AddArrayToObject(b, "seeds"), cJSON_CreateString(seed[0] ? seed : "user:onyourwave"));
    cJSON_AddBoolToObject(b, "includeTracksInResponse", 1);
    cJSON_AddBoolToObject(b, "includeWaveModel", 1);
    cJSON_AddBoolToObject(b, "interactive", 1);
    char *s = cJSON_PrintUnformatted(b);
    cJSON_Delete(b);
    return s;
}

static void *wave_thread(void *arg)
{
    wave_t *w = arg;
    pthread_mutex_lock(&g_wave_lock);

    cJSON *body = cJSON_CreateObject(), *r = NULL, *queue = cJSON_AddArrayToObject(body, "queue");
    for (int i = 0; i < w->qn; i++) cJSON_AddItemToArray(queue, cJSON_CreateString(w->queue[i]));
    if (w->fb) { cJSON_AddItemToObject(body, "feedbacks", w->fb); w->fb = NULL; }
    char path[300];
    char *esid = url_esc(w->sid);
    snprintf(path, sizeof path, "/rotor/session/%s/tracks", esid);
    free(esid);
    char *bs = cJSON_PrintUnformatted(body);
    r = api_json("POST", path, ANDROID_CLIENT, bs);
    free(bs);
    cJSON *res = cJSON_GetObjectItem(r, "result");
    if (!res || cJSON_IsTrue(cJSON_GetObjectItem(res, "unknownSession")) ||
        !cJSON_GetArraySize(cJSON_GetObjectItem(res, "sequence"))) {
        /* сессия устарела — новая по тому же сиду (отзывы старой пропадут) */
        logm(0, "волна: сессия %s устарела, новая (%s)", w->sid, w->seed[0] ? w->seed : "user:onyourwave");
        cJSON_Delete(r);
        bs = wave_new_body(w->seed);
        r = api_json("POST", "/rotor/session/new", ANDROID_CLIENT, bs);
        free(bs);
        res = cJSON_GetObjectItem(r, "result");
    }
    const char *sid = cJSON_GetStringValue(cJSON_GetObjectItem(res, "radioSessionId"));
    if (!sid) sid = w->sid;
    qlist_t ql = {0};
    cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(res, "sequence")) ql_push(&ql, cJSON_GetObjectItem(it, "track"));

    pthread_mutex_lock(&g_pl_mx);
    /* после того, что звучит и что плеер уже открыл заранее (пока шёл запрос, могли уйти дальше) */
    int base = q_idx(w->after), a = q_idx(g_pl.aud), c = q_idx(g_pl.cur);
    if (a > base) base = a;
    if (c > base) base = c;
    int m = 0, left = 0;
    if (base >= 0) {
        for (int i = base + 1; i < g_pl.n; i++) left += g_pl.q[i].sid[0] != 0;
        /* сыгранное — мимо; одни повторы и волне дальше играть нечего — лучше они, чем тишина,
         * но не текущая и не дважды из одной партии */
        for (int pass = 0; pass < 2 && !m && (!pass || !left); pass++)
            for (int i = 0; i < ql.n; i++) {
                const char *tid = ql.v[i].tid;
                int dup = !ql.v[i].ok || !strcmp(tid, g_pl.q[base].t.tid);
                for (int j = 0; j < m && !dup; j++) dup = !strcmp(ql.v[j].tid, tid);
                for (int j = 0; j < base && !dup && !pass; j++) dup = !strcmp(g_pl.q[j].t.tid, tid);
                if (!dup && !pass) dup = id_in(w->hist, w->hn, tid);
                if (!dup) ql.v[m++] = ql.v[i];
            }
    }
    if (m) {
        /* невыслушанное волны после base — вон, партия — сразу за base */
        int j = base + 1;
        for (int i = base + 1; i < g_pl.n; i++)
            if (!g_pl.q[i].sid[0]) g_pl.q[j++] = g_pl.q[i];
        g_pl.n = j;
        int k = q_insert(base + 1, ql.v, m, sid, cJSON_GetStringValue(cJSON_GetObjectItem(res, "batchId")), w->seed);
        logm(1, "волна: партия %d (прислано %d), заменено %d", k, ql.n, left);
    } else if (ql.n) {
        logm(1, "волна: в партии одни повторы (прислано %d), очередь как была", ql.n);
    }
    /* очередь не растёт бесконечно, но и не сдвигается под приложением: сыгранное
     * убираем редко (за WAVE_KEEP_MAX — примерно сутки подряд), оставляя WAVE_KEEP */
    int song = q_idx(g_pl.aud);
    if (song > WAVE_KEEP_MAX) {
        int k = song - WAVE_KEEP;
        memmove(g_pl.q, g_pl.q + k, (size_t)(g_pl.n - k) * sizeof *g_pl.q);
        g_pl.n -= k;
    }
    pthread_mutex_unlock(&g_pl_mx);
    free(ql.v);
    cJSON_Delete(r);
    cJSON_Delete(body);
    pthread_mutex_unlock(&g_wave_lock);
    free(w);
    return NULL;
}

/* зазвучала другая песня (e, NULL — нет песни): в историю — конец прошлой и начало этой;
 * волне — отзыв об уходе с прошлого трека (в отложенные), trackStarted и подкачка.
 * el, playing, now — её место и состояние; left — сколько в очереди после неё */
static void wave_song(long songid, const qent_t *e, double dur, double el, int playing, int left, double now)
{
    static play_t prev, nw;                          /* только поток сторожа */
    const char *reason = NULL;                       /* NULL — прошлой не было */
    double ptotal = 0, ppos = 0;
    cJSON *sess = NULL;
    wave_t *w = NULL;
    int wave = e && e->sid[0], force = 0;
    char id[80] = "";

    memset(&nw, 0, sizeof nw);
    if (e) {
        nw.t = e->t;
        snprintf(nw.sid, sizeof nw.sid, "%s", e->sid);
        snprintf(nw.batch, sizeof nw.batch, "%s", e->batch);
        snprintf(nw.seed, sizeof nw.seed, "%s", e->seed);
        new_uuid(nw.pid, sizeof nw.pid);
        iso_now(nw.start, sizeof nw.start);
        nw.dur = dur;
        track_ref(&e->t, id, sizeof id);
    }

    pthread_mutex_lock(&g_wv_mx);
    prev = g_wv.cur;
    if (prev.t.tid[0]) {
        /* место прошлой при смене: последнее известное плюс время игры с тех пор (паузы — мимо) */
        double len = prev.dur, pos = g_wv.pos + (g_wv.playing ? now - g_wv.pos_t : 0);
        if (len > 0 && pos > len) pos = len;
        int k = g_wv.mark && now - g_wv.mark_t < 15 ? g_wv.mark : WV_NONE;
        int fin = k == WV_NONE && (len <= 0 || pos >= len - 5);
        double played = k != WV_NONE ? g_wv.mark_played : pos;
        ppos = pos;
        ptotal = fin && len > 0 ? len : played;
        reason = fin ? "finish" : e ? "skip" : "other_track";
        if (prev.sid[0]) {
            char pid[80];
            track_ref(&prev.t, pid, sizeof pid);
            if (k != WV_DISLIKE)                     /* за dislike отзыв уже ушёл */
                pend_add(prev.sid, prev.seed, fin ? fb_event(prev.batch, "trackFinished", pid, pos, len)
                                                  : fb_event(prev.batch, "skip", pid, played, 0), &sess);
            force = !fin && k != WV_BACK;            /* пропуск вперёд, dislike — свежая партия */
        }
    }
    g_wv.songid = songid;
    g_wv.pos = el;
    g_wv.pos_t = now;
    g_wv.playing = playing;
    g_wv.cur = nw;
    g_wv.mark = WV_NONE;
    if (!wave || (g_wv.pend && strcmp(g_wv.pend_sid, nw.sid))) pend_take(&sess);   /* ушли из волны */
    if (wave) {
        if (!id_in(g_wv.hist, g_wv.hn, e->t.tid)) {
            if (g_wv.hn == WAVE_HIST) {
                memmove(g_wv.hist, g_wv.hist + 1, (WAVE_HIST - 1) * sizeof g_wv.hist[0]);
                g_wv.hn--;
            }
            snprintf(g_wv.hist[g_wv.hn++], sizeof g_wv.hist[0], "%s", id);
        }
        if ((force || left < WAVE_LOW) && (w = calloc(1, sizeof *w))) {
            snprintf(w->sid, sizeof w->sid, "%s", nw.sid);
            snprintf(w->seed, sizeof w->seed, "%s", nw.seed);
            if (prev.sid[0] && !strcmp(prev.sid, nw.sid)) track_ref(&prev.t, w->queue[w->qn++], sizeof w->queue[0]);
            snprintf(w->queue[w->qn++], sizeof w->queue[0], "%s", id);
            w->fb = g_wv.pend;                       /* отложенные — телом /tracks */
            g_wv.pend = NULL;
            w->after = songid;
            memcpy(w->hist, g_wv.hist, (size_t)g_wv.hn * sizeof g_wv.hist[0]);
            w->hn = g_wv.hn;
        }
    }
    pthread_mutex_unlock(&g_wv_mx);

    /* как приложение: история (конец, начало), потом волна */
    if (reason) plays_send(&prev, ptotal, ppos, reason);
    if (e) plays_send(&nw, 0, 0, NULL);
    rotor_flush(sess);
    if (!wave) return;
    rotor_feedback(nw.sid, nw.batch, "trackStarted", id, -1, 0);
    if (!w) return;
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 256 * 1024);
    if (pthread_create(&th, &at, wave_thread, w)) { cJSON_Delete(w->fb); free(w); }
    pthread_attr_destroy(&at);
}

/* Сторож: зазвучала другая песня (не та, что плеер открыл заранее) — история, отзывы волны,
 * соседи в память; иначе запоминает место и состояние для отзыва при смене */
static void *wave_watch(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_pl_mx);
    for (;;) {
        long id = g_pl.aud;
        int i = q_idx(id), playing = g_pl.state == PS_PLAY;
        double now = mono_now(), el = pl_el();
        pthread_mutex_lock(&g_wv_mx);
        int changed = id != g_wv.songid;
        if (!changed) {
            g_wv.pos = el;
            g_wv.pos_t = now;
            g_wv.playing = playing;
        }
        pthread_mutex_unlock(&g_wv_mx);
        if (!changed) {
            cond_wait_ms(&g_ev_cv, &g_pl_mx, 5000);
            continue;
        }
        static qent_t e;                             /* только этот поток */
        if (i >= 0) e = g_pl.q[i];
        double dur = g_pl.dur > 0 ? g_pl.dur : i >= 0 ? e.t.dur : 0;
        int left = i >= 0 ? g_pl.n - i - 1 : 0;
        pthread_mutex_unlock(&g_pl_mx);
        wave_song(id, i >= 0 ? &e : NULL, dur, el, playing, left, now);
        if (i >= 0) prefetch_around(id);
        pthread_mutex_lock(&g_pl_mx);                /* пока шли отзывы, могло смениться ещё */
    }
    return NULL;
}

/* что звучит — трек волны, о котором знает сторож */
typedef struct { char id[80], sid[160], batch[160]; double played; long song; } wcur_t;

static int wave_cur(wcur_t *c)
{
    memset(c, 0, sizeof *c);
    pthread_mutex_lock(&g_pl_mx);
    long songid = g_pl.aud;
    c->song = q_idx(songid);
    c->played = pl_el();
    pthread_mutex_unlock(&g_pl_mx);
    pthread_mutex_lock(&g_wv_mx);
    int ok = c->song >= 0 && songid == g_wv.songid && g_wv.cur.t.tid[0] && g_wv.cur.sid[0];
    if (ok) {
        track_ref(&g_wv.cur.t, c->id, sizeof c->id);
        snprintf(c->sid, sizeof c->sid, "%s", g_wv.cur.sid);
        snprintf(c->batch, sizeof c->batch, "%s", g_wv.cur.batch);
    }
    pthread_mutex_unlock(&g_wv_mx);
    return ok;
}

/* уходим с трека через наш API: сторож при смене отложит skip с этим временем, а не trackFinished */
static void wave_mark(const wcur_t *c, int kind)
{
    pthread_mutex_lock(&g_wv_mx);
    char id[80];
    track_ref(&g_wv.cur.t, id, sizeof id);
    if (kind != WV_NONE && c->id[0] && !strcmp(id, c->id)) {
        g_wv.mark = kind;
        g_wv.mark_played = c->played;
        g_wv.mark_t = mono_now();
    }
    pthread_mutex_unlock(&g_wv_mx);
}

/* очередь заменяют (/queue, /wave): в историю — конец того, что звучит; волне — skip ему и
 * отложенные разом, как приложение при смене контекста; история волны — заново */
static void wave_leave(void)
{
    static play_t p;                                 /* под mx */
    static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
    cJSON *sess = NULL;
    pthread_mutex_lock(&g_pl_mx);
    double el = pl_el();
    pthread_mutex_unlock(&g_pl_mx);
    pthread_mutex_lock(&mx);
    pthread_mutex_lock(&g_wv_mx);                    /* songid и место — сторожу, как были */
    p = g_wv.cur;
    if (p.sid[0]) {
        char id[80];
        track_ref(&p.t, id, sizeof id);
        pend_add(p.sid, p.seed, fb_event(p.batch, "skip", id, el, 0), &sess);
    }
    pend_take(&sess);
    g_wv.hn = 0;
    memset(&g_wv.cur, 0, sizeof g_wv.cur);
    g_wv.mark = WV_NONE;
    pthread_mutex_unlock(&g_wv_mx);
    if (p.t.tid[0]) plays_send(&p, el, el, "other_track");
    rotor_flush(sess);
    pthread_mutex_unlock(&mx);
}

static void h_status(req_t *r)
{
    char tok[512], qb[16], err[300], uid[32];
    get_token(tok, sizeof tok);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "version", YM_VERSION);
    cJSON_AddBoolToObject(o, "token", tok[0] != 0);
    cJSON_AddStringToObject(o, "quality", get_quality(qb, sizeof qb));
    cJSON_AddStringToObject(o, "oauth", OAUTH_URL);
    if (tok[0]) {
        cJSON *root, *res = ym("GET", "/account/status", NULL, NULL, &root, err, sizeof err);
        cJSON *acc = cJSON_GetObjectItem(res, "account");
        jtxt(cJSON_GetObjectItem(acc, "uid"), uid, sizeof uid);
        if (uid[0]) {
            const char *nm = jstr(acc, "displayName");
            if (!nm) nm = jstr(acc, "login");
            cJSON_AddStringToObject(o, "login", nm ? nm : "");
            cJSON_AddBoolToObject(o, "plus", cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(res, "plus"), "hasPlus")));
            uid_store(tok, uid);
        } else {
            if (root) cJSON_AddBoolToObject(o, "bad_token", 1);   /* Яндекс ответил, но токен не принял */
            cJSON_AddStringToObject(o, "msg", res ? "токен не принят" : err);
        }
        cJSON_Delete(root);
    }
    send_obj(r, o);
}

static void h_login(req_t *r)
{
    char v[2048], err[300], uid[32] = "";
    if (!prm(r, "token", v, sizeof v)) { send_fail(r->fd, 400, "нужен token"); return; }
    char *p = strstr(v, "access_token=");                /* можно весь адрес страницы после входа */
    if (p) {
        p += 13;
        size_t n = strcspn(p, "&# \t\r\n");
        memmove(v, p, n);
        v[n] = 0;
    }
    size_t n = strlen(v);
    int good = n >= 20 && n <= 400;
    for (size_t i = 0; good && i < n; i++)
        good = isalnum((unsigned char)v[i]) || v[i] == '_' || v[i] == '.' || v[i] == '-';
    if (!good) { send_fail(r->fd, 400, "это не похоже на токен: нужен адрес страницы целиком или только access_token"); return; }
    char dir[512];
    snprintf(dir, sizeof dir, "%s", g_token_f);
    if ((p = strrchr(dir, '/'))) { *p = 0; mkdir(dir, 0755); }
    FILE *f = fopen(g_token_f, "w");
    if (!f || fputs(v, f) < 0) { if (f) fclose(f); send_fail(r->fd, 500, "не удалось сохранить токен"); return; }
    fclose(f);
    chmod(g_token_f, 0600);
    cJSON *root, *res = ym("GET", "/account/status", NULL, NULL, &root, err, sizeof err);
    cJSON *acc = cJSON_GetObjectItem(res, "account");
    jtxt(cJSON_GetObjectItem(acc, "uid"), uid, sizeof uid);
    if (uid[0]) {
        const char *nm = jstr(acc, "displayName");
        if (!nm) nm = jstr(acc, "login");
        uid_store(v, uid);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "login", nm ? nm : "");
        cJSON_AddBoolToObject(o, "plus", cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(res, "plus"), "hasPlus")));
        send_obj(r, o);
    } else {
        char m[400];
        snprintf(m, sizeof m, "токен сохранён, но Яндекс его не принял: %s", res ? "нет пользователя" : err);
        send_fail(r->fd, 401, m);
    }
    cJSON_Delete(root);
}

static void h_logout(req_t *r)
{
    unlink(g_token_f);
    uid_store("", "");
    send_ok(r->fd, NULL);
}

static void h_quality(req_t *r)
{
    char v[16];
    if (!prm(r, "q", v, sizeof v) || (strcmp(v, "lossless") && strcmp(v, "hq") && strcmp(v, "nq"))) {
        send_fail(r->fd, 400, "q: lossless | hq | nq");
        return;
    }
    char dir[512], *p;
    snprintf(dir, sizeof dir, "%s", g_qual_f);
    if ((p = strrchr(dir, '/'))) { *p = 0; mkdir(dir, 0755); }
    FILE *f = fopen(g_qual_f, "w");
    if (!f) { send_fail(r->fd, 500, "не удалось сохранить"); return; }
    fprintf(f, "%s\n", v);
    fclose(f);
    send_ok(r->fd, NULL);
}

/* uid или ответ с ошибкой; 0 — можно продолжать */
static int need_uid(req_t *r, char *uid, size_t sz)
{
    char err[300];
    int rc = get_uid(uid, sz, err, sizeof err);
    if (rc) send_fail(r->fd, rc == -1 ? 401 : 502, err);
    return rc;
}

static void h_home(req_t *r)
{
    char uid[32], err[300], path[128], s[512];
    if (need_uid(r, uid, sizeof uid)) return;
    snprintf(path, sizeof path, "/users/%s/playlists/list", uid);
    cJSON *root, *res = ym("GET", path, NULL, NULL, &root, err, sizeof err);
    if (!res) { cJSON_Delete(root); send_fail(r->fd, 502, err); return; }
    cJSON *o = cJSON_CreateObject(), *it;
    cJSON_AddItemToObject(o, "playlists", map_json(res, pl_json, 0));
    cJSON_Delete(root);

    cJSON *pers = cJSON_AddArrayToObject(o, "personal");     /* «Для вас» — не страшно, если нет */
    res = ym("GET", "/landing3?blocks=personalplaylists", NULL, NULL, &root, err, sizeof err);
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(res, "blocks"), 0), "entities")) {
        cJSON *p = cJSON_GetObjectItem(cJSON_GetObjectItem(it, "data"), "data");
        if (cJSON_IsObject(p)) cJSON_AddItemToArray(pers, pl_json(p));
    }
    cJSON_Delete(root);

    cJSON *sts = cJSON_AddArrayToObject(o, "stations");
    res = ym("GET", "/rotor/stations/dashboard", NULL, NULL, &root, err, sizeof err);
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(res, "stations")) {
        cJSON *st = cJSON_GetObjectItem(it, "station"), *id = cJSON_GetObjectItem(st, "id");
        cJSON *icon = cJSON_GetObjectItem(st, "icon");
        const char *ty = jstr(id, "type"), *tag = jstr(id, "tag"), *nm = jstr(st, "name"), *bg = jstr(icon, "backgroundColor");
        if (!ty || !tag) continue;
        cJSON *x = cJSON_CreateObject();
        snprintf(s, sizeof s, "%s:%s", ty, tag);
        cJSON_AddStringToObject(x, "seed", s);
        cJSON_AddStringToObject(x, "name", nm ? nm : "");
        img(jstr(icon, "imageUrl"), s, sizeof s);
        cJSON_AddStringToObject(x, "cover", s);
        cJSON_AddStringToObject(x, "color", bg ? bg : "");
        cJSON_AddItemToArray(sts, x);
    }
    cJSON_Delete(root);
    send_obj(r, o);
}

static void h_likes(req_t *r)
{
    char uid[32], err[300], path[128];
    if (need_uid(r, uid, sizeof uid)) return;
    snprintf(path, sizeof path, "/users/%s/likes/tracks", uid);
    cJSON *root, *res = ym("GET", path, NULL, NULL, &root, err, sizeof err), *it;
    if (!res) { cJSON_Delete(root); send_fail(r->fd, 502, err); return; }
    cJSON *lt = cJSON_GetObjectItem(cJSON_GetObjectItem(res, "library"), "tracks");
    int n = cJSON_GetArraySize(lt);
    if (n > MAX_LIST) n = MAX_LIST;
    char (*ids)[64] = calloc((size_t)n + 1, sizeof *ids);
    int k = 0;
    cJSON_ArrayForEach(it, lt) {
        if (!ids || k >= n) break;
        char id[32], al[32];
        jtxt(cJSON_GetObjectItem(it, "id"), id, sizeof id);
        jtxt(cJSON_GetObjectItem(it, "albumId"), al, sizeof al);
        if (id[0]) snprintf(ids[k++], sizeof ids[0], "%s%s%s", id, al[0] ? ":" : "", al);
    }
    cJSON_Delete(root);
    qlist_t ql = {0};
    if (ids && tracks_by_ids(ids, k, &ql, err, sizeof err)) { free(ids); free(ql.v); send_fail(r->fd, 502, err); return; }
    free(ids);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "title", "Мне нравится");
    cJSON_AddItemToObject(o, "tracks", ql_json(&ql));
    free(ql.v);
    send_obj(r, o);
}

static void h_search(req_t *r)
{
    char q[512], err[300], path[2048];
    cJSON *o = cJSON_CreateObject();
    if (!prm(r, "q", q, sizeof q) || !q[0]) {
        cJSON_AddArrayToObject(o, "tracks");
        cJSON_AddArrayToObject(o, "albums");
        cJSON_AddArrayToObject(o, "artists");
        cJSON_AddArrayToObject(o, "playlists");
        send_obj(r, o);
        return;
    }
    char *e = url_esc(q);
    snprintf(path, sizeof path, "/search?text=%s&type=all&page=0&nocorrect=false", e);
    free(e);
    cJSON *root, *res = ym("GET", path, NULL, NULL, &root, err, sizeof err);
    if (!res) { cJSON_Delete(root); cJSON_Delete(o); send_fail(r->fd, 502, err); return; }
    qlist_t ql = {0};
    ql_arr(&ql, cJSON_GetObjectItem(cJSON_GetObjectItem(res, "tracks"), "results"));
    cJSON_AddItemToObject(o, "tracks", ql_json(&ql));
    free(ql.v);
    cJSON_AddItemToObject(o, "albums", map_json(cJSON_GetObjectItem(cJSON_GetObjectItem(res, "albums"), "results"), alb_json, 12));
    cJSON_AddItemToObject(o, "artists", map_json(cJSON_GetObjectItem(cJSON_GetObjectItem(res, "artists"), "results"), art_json, 12));
    cJSON_AddItemToObject(o, "playlists", map_json(cJSON_GetObjectItem(cJSON_GetObjectItem(res, "playlists"), "results"), pl_json, 12));
    cJSON_AddBoolToObject(o, "corrected", cJSON_IsTrue(cJSON_GetObjectItem(res, "misspellCorrected")));
    const char *t = jstr(res, "text");
    cJSON_AddStringToObject(o, "text", t ? t : q);
    cJSON_Delete(root);
    send_obj(r, o);
}

static void h_album(req_t *r)
{
    char id[32], err[300], path[128], s[600];
    if (!prm(r, "id", id, sizeof id) || !all_digits(id)) { send_fail(r->fd, 400, "нужен id альбома"); return; }
    snprintf(path, sizeof path, "/albums/%s/with-tracks", id);
    cJSON *root, *res = ym("GET", path, NULL, NULL, &root, err, sizeof err), *vol;
    if (!res) { cJSON_Delete(root); send_fail(r->fd, 502, err); return; }
    qlist_t ql = {0};
    cJSON_ArrayForEach(vol, cJSON_GetObjectItem(res, "volumes")) ql_arr(&ql, vol);
    cJSON *o = alb_json(res);                       /* id, title, artist, year, cover, n */
    cJSON_AddItemToObject(o, "tracks", ql_json(&ql));
    free(ql.v);
    snprintf(s, sizeof s, "album:%s", id);
    cJSON_AddStringToObject(o, "seed", s);
    cJSON_Delete(root);
    send_obj(r, o);
}

static void h_artist(req_t *r)
{
    char id[32], err[300], path[128], s[512];
    if (!prm(r, "id", id, sizeof id) || !all_digits(id)) { send_fail(r->fd, 400, "нужен id исполнителя"); return; }
    snprintf(path, sizeof path, "/artists/%s/brief-info", id);
    cJSON *root, *res = ym("GET", path, NULL, NULL, &root, err, sizeof err);
    if (!res) { cJSON_Delete(root); send_fail(r->fd, 502, err); return; }
    cJSON *o = art_json(cJSON_GetObjectItem(res, "artist"));   /* id, name, cover */
    qlist_t ql = {0};
    ql_arr(&ql, cJSON_GetObjectItem(res, "popularTracks"));
    cJSON_AddItemToObject(o, "tracks", ql_json(&ql));
    free(ql.v);
    cJSON_AddItemToObject(o, "albums", map_json(cJSON_GetObjectItem(res, "albums"), alb_json, 0));
    snprintf(s, sizeof s, "artist:%s", id);
    cJSON_AddStringToObject(o, "seed", s);
    cJSON_Delete(root);
    send_obj(r, o);
}

static void h_playlist(req_t *r)
{
    char uid[64], kind[32], err[300], path[160];
    int good = prm(r, "uid", uid, sizeof uid) && uid[0] && prm(r, "kind", kind, sizeof kind) && all_digits(kind);
    for (char *p = uid; good && *p; p++) good = isalnum((unsigned char)*p) || *p == '_' || *p == '.' || *p == '-';
    if (!good) { send_fail(r->fd, 400, "нужны uid и kind плейлиста"); return; }
    snprintf(path, sizeof path, "/users/%s/playlists/%s", uid, kind);
    cJSON *root, *res = ym("GET", path, NULL, NULL, &root, err, sizeof err), *it;
    if (!res) { cJSON_Delete(root); send_fail(r->fd, 502, err); return; }
    cJSON *items = cJSON_GetObjectItem(res, "tracks");
    int n = cJSON_GetArraySize(items), k = 0;
    char (*miss)[64] = calloc((size_t)n + 1, sizeof *miss);
    qlist_t ql = {0};
    cJSON_ArrayForEach(it, items) {                  /* без вложенного трека — дозапросить */
        cJSON *t = cJSON_GetObjectItem(it, "track");
        if (t) { ql_push(&ql, t); continue; }
        char id[32], al[32];
        jtxt(cJSON_GetObjectItem(it, "id"), id, sizeof id);
        jtxt(cJSON_GetObjectItem(it, "albumId"), al, sizeof al);
        if (miss && id[0] && k < MAX_LIST) snprintf(miss[k++], sizeof miss[0], "%s%s%s", id, al[0] ? ":" : "", al);
    }
    cJSON *o = pl_json(res);                         /* uid, kind, title, n, owner, cover */
    cJSON_Delete(root);
    if (k && tracks_by_ids(miss, k, &ql, err, sizeof err)) {
        free(miss); free(ql.v); cJSON_Delete(o);
        send_fail(r->fd, 502, err);
        return;
    }
    free(miss);
    cJSON_AddItemToObject(o, "tracks", ql_json(&ql));
    free(ql.v);
    send_obj(r, o);
}

/* POST: поставить треки (ids=id[:альбом],...) — заменить очередь и играть с start, или append=1 */
static void h_queue_post(req_t *r)
{
    size_t sz = (r->query ? strlen(r->query) : 0) + (r->body ? strlen(r->body) : 0) + 1;
    char *list = malloc(sz), v[16], err[300];
    if (!list || !prm(r, "ids", list, sz) || !list[0]) { free(list); send_fail(r->fd, 400, "нужен ids=id[:альбом],..."); return; }
    int start = prm(r, "start", v, sizeof v) ? atoi(v) : 0, append = prm(r, "append", v, sizeof v) && atoi(v) > 0;
    char (*ids)[64] = calloc(MAX_LIST, sizeof *ids);
    int n = 0;
    char *sp = NULL;
    for (char *tok = strtok_r(list, ", ", &sp); ids && tok && n < MAX_LIST; tok = strtok_r(NULL, ", ", &sp)) {
        if (strlen(tok) >= sizeof ids[0] || strspn(tok, "0123456789:") != strlen(tok) || !isdigit((unsigned char)*tok)) {
            free(list); free(ids);
            send_fail(r->fd, 400, "ids: числа вида 123 или 123:456 через запятую");
            return;
        }
        snprintf(ids[n++], sizeof ids[0], "%s", tok);
    }
    free(list);
    if (start < 0 || start >= n) start = 0;
    qlist_t ql = {0};
    if (!ids || tracks_by_ids(ids, n, &ql, err, sizeof err)) {
        free(ids); free(ql.v);
        send_fail(r->fd, 502, ids ? err : "нет памяти");
        return;
    }
    /* Яндекс может не вернуть часть треков: start — по id выбранного */
    char want[32];
    snprintf(want, sizeof want, "%.*s", (int)strcspn(ids[start], ":"), ids[start]);
    free(ids);
    int s = 0;
    for (int i = 0; i < ql.n; i++) if (!strcmp(ql.v[i].tid, want)) { s = i; break; }
    if (!append) wave_leave();
    int k = queue_play(ql.v, ql.n, s, append, NULL, NULL, NULL, err, sizeof err);
    free(ql.v);
    if (k < 0) { send_fail(r->fd, k == -2 ? 503 : 400, err); return; }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "added", k);
    send_obj(r, o);
}

/* «Моя волна» (seed=user:onyourwave) или станция / альбом / исполнитель (seed из ответов) */
static void h_wave(req_t *r)
{
    char seed[160] = "", err[300], sid[160] = "", batch[160] = "";
    if (!prm(r, "seed", seed, sizeof seed) || !seed[0]) snprintf(seed, sizeof seed, "user:onyourwave");
    size_t sl = strlen(seed);
    int good = sl >= 3 && sl <= 120;
    for (size_t i = 0; good && i < sl; i++)
        good = isalnum((unsigned char)seed[i]) || strchr("_.:-", seed[i]);
    if (!good) { send_fail(r->fd, 400, "плохой seed"); return; }
    char *bs = wave_new_body(seed);
    cJSON *root, *res = ym("POST", "/rotor/session/new", "application/json", bs, &root, err, sizeof err), *it;
    free(bs);
    const char *s1 = jstr(res, "radioSessionId"), *s2 = jstr(res, "batchId");
    snprintf(sid, sizeof sid, "%s", s1 ? s1 : "");
    snprintf(batch, sizeof batch, "%s", s2 ? s2 : "");
    qlist_t ql = {0};
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(res, "sequence")) ql_push(&ql, cJSON_GetObjectItem(it, "track"));
    cJSON_Delete(root);
    if (!sid[0] || !ql.n) {
        free(ql.v);
        send_fail(r->fd, 502, res ? "волна не запустилась (нужна подписка Плюс?)" : err);
        return;
    }
    wave_leave();
    rotor_feedback(sid, NULL, "radioStarted", NULL, -1, 0);   /* как приложение: без batchId */
    int k = queue_play(ql.v, ql.n, 0, 0, sid, batch, seed, err, sizeof err);
    free(ql.v);
    if (k < 0) { send_fail(r->fd, k == -2 ? 503 : 400, err); return; }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "added", k);
    send_obj(r, o);
}

/* like / dislike (dislike ещё и пропускает трек) */
static void h_like(req_t *r)
{
    char id[32], al[32] = "", uid[32], err[300], path[160];
    int like = !strcmp(r->path, "/like");
    if (!prm(r, "id", id, sizeof id) || !all_digits(id) || (prm(r, "a", al, sizeof al) && al[0] && !all_digits(al))) {
        send_fail(r->fd, 400, "нужен id трека (и a — альбом)");
        return;
    }
    if (need_uid(r, uid, sizeof uid)) return;
    snprintf(path, sizeof path, "/users/%s/%s/tracks/add-multiple", uid, like ? "likes" : "dislikes");
    buf_t b = {0};
    bput(&b, "track-ids=");
    bput(&b, id);
    if (al[0]) { bput(&b, "%3A"); bput(&b, al); }
    cJSON *root, *res = ym("POST", path, FORM, b.p, &root, err, sizeof err);
    free(b.p);
    cJSON_Delete(root);
    if (!res) { send_fail(r->fd, 502, err); return; }
    /* играющий трек волны — отзыв и в её сессию, как в приложении */
    wcur_t wc;
    int wv = wave_cur(&wc), cur = wv && id_in(&wc.id, 1, id);
    if (cur) rotor_feedback(wc.sid, wc.batch, like ? "like" : "dislike", wc.id, like ? -1 : wc.played, 0);
    if (!like && player_active()) {
        if (wv) wave_mark(&wc, cur ? WV_DISLIKE : WV_FWD);
        pthread_mutex_lock(&g_pl_mx);
        int i = q_idx(g_pl.aud);
        if (i >= 0 && i + 1 < g_pl.n) pl_go(i + 1, 0, PS_PLAY);
        else if (i >= 0) pl_stop();
        pthread_mutex_unlock(&g_pl_mx);
    }
    send_ok(r->fd, NULL);
}

/* перед командой пульта: уход с трека волны — сторож пошлёт skip, а не trackFinished */
static void prov_ctl(const char *c, long to)
{
    int kind = !strcmp(c, "next") ? WV_FWD : !strcmp(c, "prev") ? WV_BACK : WV_NONE;
    wcur_t wc;
    if ((kind != WV_NONE || to >= 0) && wave_cur(&wc)) {
        if (to >= 0) kind = to > wc.song ? WV_FWD : to < wc.song ? WV_BACK : WV_NONE;
        wave_mark(&wc, kind);
    }
}

static const route_t g_routes[] = {
    { "/",         h_index,    "этот список" },
    { "/status",   h_status,   "версия, вход (token, login, plus), качество, ссылка oauth" },
    { "/login",    h_login,    "POST token=<access_token или адрес страницы после входа>" },
    { "/logout",   h_logout,   "POST: удалить токен" },
    { "/quality",  h_quality,  "POST q=lossless|hq|nq" },
    { "/home",     h_home,     "плейлисты, «Для вас», станции" },
    { "/likes",    h_likes,    "«Мне нравится»" },
    { "/search",   h_search,   "?q=" },
    { "/album",    h_album,    "?id=" },
    { "/artist",   h_artist,   "?id=" },
    { "/playlist", h_playlist, "?uid=&kind=" },
    { "/now",      h_now,      "что играет" },
    { "/queue",    NULL,       "GET ?before=5&after=10 — соседи текущей; POST ids=id[:альбом],...&start=N[&append=1]" },
    { "/wave",     h_wave,     "POST seed=user:onyourwave | станция | album:<id> | artist:<id>" },
    { "/like",     h_like,     "POST id=&a=" },
    { "/dislike",  h_like,     "POST id=&a= — и следующий трек" },
    { "/next",     h_ctl,      "" },
    { "/prev",     h_ctl,      "" },
    { "/toggle",   h_ctl,      "пауза / игра" },
    { "/play",     h_ctl,      "?pos=N — песня очереди" },
    { "/pause",    h_ctl,      "" },
    { "/stop",     h_ctl,      "" },
    { "/seek",     h_ctl,      "?t=<сек> — с начала трека | ?d=<±сек> — от текущего места" },
    { "/output",   h_output,   "POST, только с платы: Фокс включил другой плеер — освободить ALSA" },
};

static void usage(void)
{
    fprintf(stderr,
        "ymusicd " YM_VERSION " — Яндекс Музыка: плеер и API для приложения на ПК\n"
        "  -l адрес     слушать (0.0.0.0)\n"
        "  -p порт      (6601)\n"
        "  -t файл      токен OAuth (/var/lib/ymusic/token)\n"
        "  -q файл      качество lossless|hq|nq (/var/lib/ymusic/quality)\n"
        "  -d устройство ALSA (default)\n"
        "  -c папка     служебные файлы: active — Яндекс Музыка выбрана плеером (/tmp/ymusic)\n"
        "  -a URL       адрес API (https://api.music.yandex.net)\n"
        "  -T raw|encraw транспорт (encraw)\n"
        "  -v           подробный журнал\n");
}

int main(int argc, char **argv)
{
    int o;
    while ((o = getopt(argc, argv, "l:p:t:q:d:c:a:T:vh")) != -1) {
        switch (o) {
        case 'l': g_listen = optarg; break;
        case 'p': g_port = atoi(optarg); break;
        case 't': g_token_f = optarg; break;
        case 'q': g_qual_f = optarg; break;
        case 'd': g_dev = optarg; break;
        case 'c': g_cover_d = optarg; break;
        case 'a': g_api = optarg; break;
        case 'T': g_transport = optarg; break;
        case 'v': g_verbose = 1; break;
        default: usage(); return o == 'h' ? 0 : 1;
        }
    }
    logm(0, "версия %s, %s:%d, API %s", YM_VERSION, g_listen, g_port, g_api);
    return core_run(g_routes, sizeof g_routes / sizeof g_routes[0], wave_watch);
}
