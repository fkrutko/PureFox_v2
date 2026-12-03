/*
 * zvukd — Звук (zvuk.com) для PureFox: API для приложения на ПК и свой плеер.
 *
 * Отдельный плеер Фокса, как NAA или APScream: процесс запускает /etc/rc.pure/S95zvuk, когда
 * на главной выбран «Звук», и завершает переключение на другой плеер.
 *
 * HTTP на 0.0.0.0:6602, те же адреса и ответы, что у ymusicd (приложение на ПК одно на обе
 * службы). Ответы — JSON с "ok": true|false (при false — "msg" и код 4xx/5xx).
 *
 *   Вход:     GET /status · POST /login token= · POST /logout · POST /quality q=lossless|hq|nq
 *             POST /popular v=low|mid|high
 *   Музыка:   GET /home · /likes · /search?q= · /album?id= · /artist?id= · /playlist?kind=
 *   Очередь:  POST /queue ids=id,...&start=N[&append=1] · POST /wave seed= · GET /queue?before=5&after=10 · GET /now
 *   Пульт:    /next /prev /toggle /play[?pos=N] /pause /stop /seek?t=|d= · POST /like /dislike id=
 *
 * API Звука: GraphQL https://zvuk.com/api/v1/graphql и https://zvuk.com/api/tiny, заголовок
 * X-Auth-Token. Токен — поле "token" страницы https://zvuk.com/api/tiny/profile, открытой в
 * браузере после входа на zvuk.com (без входа там анонимный токен — только 128 кбит/с). Запросы
 * идут как из браузера (User-Agent, Referer, Origin, куки): защита от ботов отвечает на первый
 * запрос 307 с кукой, а без заголовков браузера — HTTP 418.
 * Ссылки на файл — getStream: mid (MP3 128), high (MP3 320), flac (FLAC в MP4, без DRM); файлы
 * не шифрованы. Плеер, декодеры и вывод в ALSA — общие с ymusicd: ../stream-core/player.c.
 * Волна: личная — personalWaveContent, радио по альбому/исполнителю/треку/плейлисту —
 * recommenderRadio (запросы — как в github.com/korenskoy/zvuk-swift); сессии нет, партии
 * дописываются в конец очереди. Личной волне — отзыв о каждом треке, как сайт (contentInput).
 * Истории прослушиваний в этом API нет.
 *
 * Сборка:  cc -O2 -I../stream-core -o zvukd zvukd.c ../stream-core/cJSON.c
 *              -lcurl -lcrypto -lasound -lFLAC -lmad -lsoxr -lm -lpthread
 * GPL-2.0+
 */
#define ZV_VERSION      "1.3"
#define BROWSER_UA      "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) " \
                        "Chrome/131.0.0.0 Safari/537.36"
#define USER_AGENT      BROWSER_UA
#define COVER_SIZE      "400x400"
#define TOKEN_URL       "https://zvuk.com/api/tiny/profile"

/* общий плеер: ../stream-core/player.c */
#define CORE_NAME       "zvukd"
#define CORE_VERSION    ZV_VERSION
#define CORE_TITLE      "Звук"
#define CORE_SVC        "zvuk"
#define CORE_PORT       6602
#define CORE_DIR        "/var/lib/zvuk"
#define CORE_TMP        "/tmp/zvuk"
#define CORE_ACTIVE     0
#define CORE_COOKIES    1                    /* защита от ботов: 307 на себя же с кукой spid/spsc */
#include "player.c"

/* ---------- настройки Звука ---------- */
static const char *g_base = "https://zvuk.com";

/* «Плейлисты для вас»: у каждого пользователя свои, номера постоянные */
static const char *g_synth[] = { "3", "4", "6", "11", "12", "13", "14", "15" };

/* качество как у ymusicd: lossless — FLAC, hq — MP3 320, nq — MP3 128 */
static const char *get_quality(char *buf, size_t sz)
{
    read_small_file(g_qual_f, buf, sz);
    if (strcmp(buf, "hq") && strcmp(buf, "nq")) strcpy(buf, "lossless");
    return buf;
}

/* «Популярность» личной волны, как ползунок сайта «Настроить поток»: low | mid | high.
 * Сайт хранит её только у себя (localStorage) и шлёт в каждом personalWaveContent:
 * options.popular = 0 (low, редкое) | null (mid, по умолчанию) | 1 (high, популярное) */
static const char *g_pop_f = CORE_DIR "/popular";

static const char *get_popular(char *buf, size_t sz)
{
    read_small_file(g_pop_f, buf, sz);
    if (strcmp(buf, "low") && strcmp(buf, "high")) strcpy(buf, "mid");
    return buf;
}

/* ---------- запросы к Звуку ---------- */
/* path — после g_base; jbody — POST application/json, NULL — GET */
static int zv_http(const char *path, const char *jbody, buf_t *out, long *status)
{
    char url[4096], tok[512], h[600];
    snprintf(url, sizeof url, "%s%s", g_base, path);
    CURL *c = curl_easy_init();
    if (!c) return -1;
    struct curl_slist *hs = NULL;
    get_token(tok, sizeof tok);
    if (tok[0]) {
        snprintf(h, sizeof h, "X-Auth-Token: %s", tok);
        hs = curl_slist_append(hs, h);
    }
    hs = curl_slist_append(hs, "Accept: application/json, text/plain, */*");
    hs = curl_slist_append(hs, "Accept-Language: ru-RU,ru;q=0.9,en-US;q=0.8,en;q=0.7");
    hs = curl_slist_append(hs, "Referer: https://zvuk.com/");
    hs = curl_slist_append(hs, "Origin: https://zvuk.com");
    if (jbody) hs = curl_slist_append(hs, "Content-Type: application/json");
    hs = curl_slist_append(hs, "Expect:");
    curl_easy_setopt(c, CURLOPT_SHARE, g_share);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hs);
    curl_easy_setopt(c, CURLOPT_USERAGENT, BROWSER_UA);
    /* защита от ботов (ServicePipe) отвечает на первый запрос 307 на тот же адрес и ставит куки
     * spid/spsc: как браузер — держать их (общая банка в g_share) и идти по переадресации */
    curl_easy_setopt(c, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, cb_mem);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 25L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    if (jbody) {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, jbody);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(jbody));
    }
    CURLcode rc = curl_easy_perform(c);
    *status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, status);
    double tt = 0;
    curl_easy_getinfo(c, CURLINFO_TOTAL_TIME, &tt);
    curl_slist_free_all(hs);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) {
        logm(0, "API %s: %s (curl %d)", path, curl_easy_strerror(rc), (int)rc);
        return -1;
    }
    logm(1, "API %s -> %ld (%zu B, %.3f с)", path, *status, out->n, tt);
    return 0;
}

/* ответ как JSON; NULL — ошибка, текст в err */
static cJSON *zv_json(const char *path, const char *jbody, char *err, size_t esz)
{
    buf_t b = {0};
    long st = 0;
    if (zv_http(path, jbody, &b, &st)) {
        free(b.p);
        snprintf(err, esz, "нет связи с zvuk.com");
        return NULL;
    }
    const char *p = b.p ? b.p : "";
    while (isspace((unsigned char)*p)) p++;
    cJSON *j = NULL;
    if (st == 418 || *p == '<') {
        /* защита от ботов (ServicePipe): HTML вместо JSON */
        snprintf(err, esz, "Звук: защита от ботов не пропустила запрос (HTTP %ld), попробуйте позже", st);
    } else if (st == 401 || st == 403) {
        char tok[8];
        get_token(tok, sizeof tok);
        snprintf(err, esz, tok[0] ? "Звук: токен не принят — войдите заново" : "нужно войти в Звук (POST /login)");
    } else if (!(j = cJSON_Parse(p))) {
        snprintf(err, esz, "Звук: непонятный ответ (HTTP %ld)", st);
        logm(0, "API %s -> HTTP %ld, не JSON (%zu Б): %.120s", path, st, b.n, p);
    }
    free(b.p);
    return j;
}

/* GraphQL: data из ответа; NULL — ошибка, текст в err. vars забирает. *root удаляет вызывающий */
static cJSON *gql(const char *op, const char *query, cJSON *vars, cJSON **root, char *err, size_t esz)
{
    cJSON *b = cJSON_CreateObject();
    cJSON_AddStringToObject(b, "operationName", op);
    cJSON_AddItemToObject(b, "variables", vars ? vars : cJSON_CreateObject());
    cJSON_AddStringToObject(b, "query", query);
    char *body = cJSON_PrintUnformatted(b);
    cJSON_Delete(b);
    *root = zv_json("/api/v1/graphql", body ? body : "{}", err, esz);
    free(body);
    if (!*root) return NULL;
    cJSON *data = cJSON_GetObjectItem(*root, "data"), *e = cJSON_GetArrayItem(cJSON_GetObjectItem(*root, "errors"), 0);
    if (e) {
        const char *m = jstr(e, "message");
        logm(0, "GraphQL %s: %s", op, m ? m : "ошибка");
        if (!cJSON_IsObject(data)) {
            int unauth = m && (strstr(m, "nauthori") || strstr(m, "nauthenti"));
            snprintf(err, esz, unauth ? "Звук: токен не принят — войдите заново" : "Звук: %s", m ? m : "ошибка");
            return NULL;
        }
    }
    if (!cJSON_IsObject(data)) { snprintf(err, esz, "Звук: пустой ответ"); return NULL; }
    return data;
}

/* {"ids": [...]} */
static cJSON *ids_vars(const char *const *ids, int n)
{
    cJSON *v = cJSON_CreateObject(), *a = cJSON_AddArrayToObject(v, "ids");
    for (int i = 0; i < n; i++) cJSON_AddItemToArray(a, cJSON_CreateString(ids[i]));
    return v;
}

static cJSON *id_vars(const char *id)
{
    return ids_vars(&id, 1);
}

/* профиль владельца токена (result /api/tiny/profile); NULL — ошибка */
static cJSON *zv_profile(cJSON **root, char *err, size_t esz)
{
    *root = zv_json("/api/tiny/profile", NULL, err, esz);
    cJSON *r = cJSON_GetObjectItem(*root, "result");
    if (*root && !cJSON_IsObject(r)) snprintf(err, esz, "Звук: нет профиля");
    return cJSON_IsObject(r) ? r : NULL;
}

static int is_anon(cJSON *prof)
{
    cJSON *a = cJSON_GetObjectItem(prof, "is_anonymous");
    if (!a) a = cJSON_GetObjectItem(prof, "isAnonymous");
    return cJSON_IsTrue(a);
}

static void prof_name(cJSON *prof, char *out, size_t sz)
{
    const char *n = jstr(prof, "name");
    if (!n || !*n) n = jstr(prof, "username");
    if (n && *n) snprintf(out, sz, "%s", n);
    else jtxt(cJSON_GetObjectItem(prof, "id"), out, sz);
}

/* Чей токен: 1 — пользователя (name — имя, если профиль отдали), 0 — анонимный или не принят,
 * -1 — Звук не ответил; текст ошибки в err. /api/tiny бывает закрыт защитой от ботов (HTTP 418,
 * с 2026-10), GraphQL — нет: тогда токен проверяется коллекцией, она есть только у вошедшего */
static int zv_whoami(char *name, size_t nsz, char *err, size_t esz)
{
    cJSON *root, *p = zv_profile(&root, err, esz);
    name[0] = 0;
    if (p) {
        int ok = !is_anon(p);
        if (ok) prof_name(p, name, nsz);
        else snprintf(err, esz, "анонимный токен — войдите на zvuk.com и возьмите токен снова");
        cJSON_Delete(root);
        return ok;
    }
    cJSON_Delete(root);
    logm(0, "профиль: %s — проверяю токен через GraphQL", err);
    cJSON *data = gql("userPlaylists", "query userPlaylists { collection { playlists { id } } }",
                      NULL, &root, err, esz);
    int r = data ? 1 : root || strstr(err, "токен") ? 0 : -1;
    cJSON_Delete(root);
    return r;
}

/* ---------- ссылка на файл трека ---------- */
static int file_info(const char *tid, finfo_t *fi, char *err, size_t esz)
{
    char qbuf[16];
    const char *q = get_quality(qbuf, sizeof qbuf);
    if (cache_get(tid, q, INFO_TTL, fi)) return 0;

    cJSON *root, *data = gql("getStream",
        "query getStream($ids: [ID!]!) { mediaContents(ids: $ids) { ... on Track { stream { expire flac high mid } } } }",
        id_vars(tid), &root, err, esz);
    cJSON *s = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(data, "mediaContents"), 0), "stream");
    const char *fl = jstr(s, "flac"), *hi = jstr(s, "high"), *mid = jstr(s, "mid");
    if (fl && !*fl) fl = NULL;
    if (hi && !*hi) hi = NULL;
    if (mid && !*mid) mid = NULL;
    /* выбранное качество, нет его — ближайшее ниже, нет и его — что есть */
    const char *want = !strcmp(q, "lossless") ? fl : !strcmp(q, "hq") ? hi : mid;
    const char *url = want ? want : !strcmp(q, "lossless") && hi ? hi : mid ? mid : hi;
    if (!url) {
        if (data) snprintf(err, esz, "Звук не дал ссылку на трек (подписка? токен?)");
        cJSON_Delete(root);
        if (!cache_get(tid, q, -1, fi)) return -1;
        logm(0, "трек %s: %s — пробую прежнюю ссылку", tid, err);
        return 0;
    }
    memset(fi, 0, sizeof *fi);
    snprintf(fi->tid, sizeof fi->tid, "%s", tid);
    snprintf(fi->quality, sizeof fi->quality, "%s", q);
    snprintf(fi->url, sizeof fi->url, "%s", url);
    snprintf(fi->codec, sizeof fi->codec, "%s", url == fl ? "flac-mp4" : "mp3");
    fi->t = time(NULL);
    const char *what = url == fl ? "FLAC" : url == hi ? "MP3 320" : "MP3 128";
    if (url != want) logm(0, "трек %s: в качестве %s нет, играет %s", tid, q, what);
    else logm(1, "трек %s: %s", tid, what);
    cJSON_Delete(root);
    cache_put(fi);
    return 0;
}

/* ---------- JSON для приложения ---------- */
/* обложка: "https://cdn-image.zvuk.com/pic?id=1&size={size}&type=release" -> size=400x400 */
static void img(cJSON *image, char *out, size_t sz)
{
    const char *src = jstr(image, "src");
    out[0] = 0;
    if (!src || !*src) return;
    const char *pre = src[0] == '/' ? "https://zvuk.com" : "";
    const char *ph = strstr(src, "{size}");
    if (ph) { snprintf(out, sz, "%s%.*s%s%s", pre, (int)(ph - src), src, COVER_SIZE, ph + 6); return; }
    if (strstr(src, "size=")) { snprintf(out, sz, "%s%s", pre, src); return; }
    snprintf(out, sz, "%s%s%ssize=%s", pre, src, strchr(src, '?') ? "&" : "?", COVER_SIZE);
}

static void names(cJSON *arr, char *out, size_t sz)
{
    out[0] = 0;
    cJSON *a;
    cJSON_ArrayForEach(a, arr) {
        const char *n = jstr(a, "title");
        if (!n || !*n) continue;
        size_t l = strlen(out);
        snprintf(out + l, sz - l, "%s%s", l ? ", " : "", n);
    }
}

#define TRACK_F "id title duration artists { title } release { id title image { src } }"
#define RELEASE_F "id title date image { src } artists { title }"

static int track_fields(cJSON *t, qtrack_t *q)
{
    memset(q, 0, sizeof *q);
    jtxt(cJSON_GetObjectItem(t, "id"), q->tid, sizeof q->tid);
    if (!q->tid[0]) return -1;
    cJSON *rel = cJSON_GetObjectItem(t, "release");
    jtxt(cJSON_GetObjectItem(rel, "id"), q->aid, sizeof q->aid);
    const char *ti = jstr(t, "title"), *al = jstr(rel, "title");
    snprintf(q->title, sizeof q->title, "%s", ti ? ti : "");
    names(cJSON_GetObjectItem(t, "artists"), q->artist, sizeof q->artist);
    snprintf(q->album, sizeof q->album, "%s", al ? al : "");
    img(cJSON_GetObjectItem(rel, "image"), q->cover, sizeof q->cover);
    cJSON *d = cJSON_GetObjectItem(t, "duration");
    q->dur = cJSON_IsNumber(d) ? d->valuedouble : 0;
    q->ok = all_digits(q->tid);
    return 0;
}

/* плейлист — как у ymusicd: kind — его id, uid пусто */
static cJSON *pl_json(cJSON *p)
{
    cJSON *o = cJSON_CreateObject();
    char s[512];
    const char *t = jstr(p, "title");
    cJSON_AddStringToObject(o, "uid", "");
    jtxt(cJSON_GetObjectItem(p, "id"), s, sizeof s);
    cJSON_AddStringToObject(o, "kind", s);
    cJSON_AddStringToObject(o, "title", t ? t : "");
    cJSON_AddNumberToObject(o, "n", cJSON_GetArraySize(cJSON_GetObjectItem(p, "tracks")));
    cJSON_AddStringToObject(o, "owner", "");
    img(cJSON_GetObjectItem(p, "image"), s, sizeof s);
    cJSON_AddStringToObject(o, "cover", s);
    return o;
}

static cJSON *alb_json(cJSON *a)
{
    cJSON *o = cJSON_CreateObject();
    char s[512];
    const char *t = jstr(a, "title"), *d = jstr(a, "date");
    jtxt(cJSON_GetObjectItem(a, "id"), s, sizeof s);
    cJSON_AddStringToObject(o, "id", s);
    cJSON_AddStringToObject(o, "title", t ? t : "");
    names(cJSON_GetObjectItem(a, "artists"), s, sizeof s);
    cJSON_AddStringToObject(o, "artist", s);
    int y = d && isdigit((unsigned char)d[0]) ? atoi(d) : 0;    /* "1991-01-01T00:00:00" */
    cJSON_AddNumberToObject(o, "year", y > 1000 && y < 3000 ? y : 0);
    img(cJSON_GetObjectItem(a, "image"), s, sizeof s);
    cJSON_AddStringToObject(o, "cover", s);
    cJSON_AddNumberToObject(o, "n", cJSON_GetArraySize(cJSON_GetObjectItem(a, "tracks")));
    return o;
}

static cJSON *art_json(cJSON *a)
{
    cJSON *o = cJSON_CreateObject();
    char s[512];
    const char *t = jstr(a, "title");
    jtxt(cJSON_GetObjectItem(a, "id"), s, sizeof s);
    cJSON_AddStringToObject(o, "id", s);
    cJSON_AddStringToObject(o, "name", t ? t : "");
    img(cJSON_GetObjectItem(a, "image"), s, sizeof s);
    cJSON_AddStringToObject(o, "cover", s);
    return o;
}

static cJSON *map_json(cJSON *arr, cJSON *(*f)(cJSON *), int max)
{
    cJSON *a = cJSON_CreateArray(), *it;
    int i = 0;
    cJSON_ArrayForEach(it, arr) {
        if (!cJSON_IsObject(it)) continue;
        if (max && i++ >= max) break;
        cJSON_AddItemToArray(a, f(it));
    }
    return a;
}

/* треки по id, пачками по 100, в том же порядке */
static int tracks_by_ids(char (*ids)[64], int n, qlist_t *l, char *err, size_t esz)
{
    for (int i = 0; i < n; i += 100) {
        cJSON *v = cJSON_CreateObject(), *a = cJSON_AddArrayToObject(v, "ids");
        for (int j = i; j < n && j < i + 100; j++) cJSON_AddItemToArray(a, cJSON_CreateString(ids[j]));
        cJSON *root, *data = gql("getTracks", "query getTracks($ids: [ID!]!) { getTracks(ids: $ids) { " TRACK_F " } }",
                                 v, &root, err, esz);
        if (data) ql_arr(l, cJSON_GetObjectItem(data, "getTracks"));
        cJSON_Delete(root);
        if (!data) return -1;
    }
    return 0;
}

/* ---------- API для клиентов ---------- */
static void h_status(req_t *r)
{
    char tok[512], qb[16], pb[16], err[300], nm[256];
    get_token(tok, sizeof tok);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "service", "zvuk");
    cJSON_AddStringToObject(o, "version", ZV_VERSION);
    cJSON_AddBoolToObject(o, "token", tok[0] != 0);
    cJSON_AddStringToObject(o, "quality", get_quality(qb, sizeof qb));
    cJSON_AddStringToObject(o, "popular", get_popular(pb, sizeof pb));
    cJSON_AddStringToObject(o, "oauth", TOKEN_URL);
    if (tok[0]) {
        int w = zv_whoami(nm, sizeof nm, err, sizeof err);
        if (w > 0) {
            cJSON_AddStringToObject(o, "login", nm);
        } else {
            if (!w) cJSON_AddBoolToObject(o, "bad_token", 1);   /* Звук ответил: токен не тот */
            cJSON_AddStringToObject(o, "msg", err);
        }
    }
    send_obj(r, o);
}

/* токен: сам токен или страница /api/tiny/profile целиком ({"result":{..."token":"..."}}) */
static void h_login(req_t *r)
{
    char v[8192], err[300], nm[256];
    if (!prm(r, "token", v, sizeof v)) { send_fail(r->fd, 400, "нужен token"); return; }
    char *p = strstr(v, "\"token\"");
    if (p) {
        p = strchr(p + 7, '"');
        size_t n = p ? strcspn(p + 1, "\"") : 0;
        if (p) { memmove(v, p + 1, n); v[n] = 0; }
    }
    size_t n = strlen(v);
    int good = n >= 16 && n <= 400;
    for (size_t i = 0; good && i < n; i++)
        good = isalnum((unsigned char)v[i]) || v[i] == '_' || v[i] == '.' || v[i] == '-';
    if (!good) { send_fail(r->fd, 400, "это не похоже на токен: нужна страница zvuk.com/api/tiny/profile целиком или поле token"); return; }
    char dir[512];
    snprintf(dir, sizeof dir, "%s", g_token_f);
    if ((p = strrchr(dir, '/'))) { *p = 0; mkdir(dir, 0755); }
    FILE *f = fopen(g_token_f, "w");
    if (!f || fputs(v, f) < 0) { if (f) fclose(f); send_fail(r->fd, 500, "не удалось сохранить токен"); return; }
    fclose(f);
    chmod(g_token_f, 0600);
    if (zv_whoami(nm, sizeof nm, err, sizeof err) > 0) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "login", nm);
        send_obj(r, o);
    } else {
        char m[400];
        snprintf(m, sizeof m, "токен сохранён, но Звук его не принял: %s", err);
        send_fail(r->fd, 401, m);
    }
}

static void h_logout(req_t *r)
{
    unlink(g_token_f);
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

/* POST v=low|mid|high — со следующей партии личной волны */
static void h_popular(req_t *r)
{
    char v[16];
    if (!prm(r, "v", v, sizeof v) || (strcmp(v, "low") && strcmp(v, "mid") && strcmp(v, "high"))) {
        send_fail(r->fd, 400, "v: low | mid | high");
        return;
    }
    char dir[512], *p;
    snprintf(dir, sizeof dir, "%s", g_pop_f);
    if ((p = strrchr(dir, '/'))) { *p = 0; mkdir(dir, 0755); }
    FILE *f = fopen(g_pop_f, "w");
    if (!f) { send_fail(r->fd, 500, "не удалось сохранить"); return; }
    fprintf(f, "%s\n", v);
    fclose(f);
    send_ok(r->fd, NULL);
}

/* нужен токен; 0 — можно продолжать */
static int need_token(req_t *r)
{
    char tok[512];
    get_token(tok, sizeof tok);
    if (tok[0]) return 0;
    send_fail(r->fd, 401, "нужно войти в Звук (POST /login)");
    return -1;
}

static void h_home(req_t *r)
{
    char err[300];
    if (need_token(r)) return;
    cJSON *root, *data = gql("userPlaylists", "query userPlaylists { collection { playlists { id } } }",
                             NULL, &root, err, sizeof err), *it;
    if (!data) { cJSON_Delete(root); send_fail(r->fd, 502, err); return; }
    cJSON *v = cJSON_CreateObject(), *ids = cJSON_AddArrayToObject(v, "ids");
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(cJSON_GetObjectItem(data, "collection"), "playlists")) {
        char id[32];
        jtxt(cJSON_GetObjectItem(it, "id"), id, sizeof id);
        if (id[0]) cJSON_AddItemToArray(ids, cJSON_CreateString(id));
    }
    cJSON_Delete(root);
    cJSON *o = cJSON_CreateObject();
    if (cJSON_GetArraySize(ids)) {
        data = gql("getPlaylists", "query getPlaylists($ids: [ID!]!) { getPlaylists(ids: $ids) { id title image { src } tracks { id } } }",
                   v, &root, err, sizeof err);
        if (!data) { cJSON_Delete(root); cJSON_Delete(o); send_fail(r->fd, 502, err); return; }
        cJSON_AddItemToObject(o, "playlists", map_json(cJSON_GetObjectItem(data, "getPlaylists"), pl_json, 0));
        cJSON_Delete(root);
    } else {
        cJSON_Delete(v);
        cJSON_AddArrayToObject(o, "playlists");
    }
    /* «Плейлисты для вас» — не страшно, если нет */
    data = gql("getShortPlaylist", "query getShortPlaylist($ids: [ID!]!) { getPlaylists(ids: $ids) { id title image { src } } }",
               ids_vars(g_synth, (int)(sizeof g_synth / sizeof g_synth[0])), &root, err, sizeof err);
    cJSON_AddItemToObject(o, "personal", map_json(cJSON_GetObjectItem(data, "getPlaylists"), pl_json, 0));
    cJSON_Delete(root);
    cJSON_AddArrayToObject(o, "stations");
    send_obj(r, o);
}

static void h_likes(req_t *r)
{
    char err[300];
    if (need_token(r)) return;
    cJSON *v = cJSON_CreateObject();
    cJSON_AddStringToObject(v, "orderBy", "dateAdded");
    cJSON_AddStringToObject(v, "orderDirection", "desc");
    cJSON *root, *data = gql("userTracks",
        "query userTracks($orderBy: TrackOrderByType, $orderDirection: OrderDirectionType) "
        "{ collection { tracks(orderBy: $orderBy, orderDirection: $orderDirection) { id } } }",
        v, &root, err, sizeof err), *it;
    if (!data) { cJSON_Delete(root); send_fail(r->fd, 502, err); return; }
    cJSON *lt = cJSON_GetObjectItem(cJSON_GetObjectItem(data, "collection"), "tracks");
    int n = cJSON_GetArraySize(lt), k = 0;
    if (n > MAX_LIST) n = MAX_LIST;
    char (*ids)[64] = calloc((size_t)n + 1, sizeof *ids);
    cJSON_ArrayForEach(it, lt) {
        if (!ids || k >= n) break;
        jtxt(cJSON_GetObjectItem(it, "id"), ids[k], sizeof ids[0]);
        if (ids[k][0]) k++;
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
    char q[512], err[300];
    cJSON *o = cJSON_CreateObject();
    if (!prm(r, "q", q, sizeof q) || !q[0]) {
        cJSON_AddArrayToObject(o, "tracks");
        cJSON_AddArrayToObject(o, "albums");
        cJSON_AddArrayToObject(o, "artists");
        cJSON_AddArrayToObject(o, "playlists");
        send_obj(r, o);
        return;
    }
    cJSON *v = cJSON_CreateObject();
    cJSON_AddStringToObject(v, "query", q);
    cJSON *root, *data = gql("search",
        "query search($query: String) { search(query: $query) { "
        "tracks(limit: 30) { items { " TRACK_F " } } "
        "releases(limit: 12) { items { " RELEASE_F " } } "
        "artists(limit: 12) { items { id title image { src } } } "
        "playlists(limit: 12) { items { id title image { src } } } } }",
        v, &root, err, sizeof err);
    if (!data) { cJSON_Delete(root); cJSON_Delete(o); send_fail(r->fd, 502, err); return; }
    cJSON *s = cJSON_GetObjectItem(data, "search");
    qlist_t ql = {0};
    ql_arr(&ql, cJSON_GetObjectItem(cJSON_GetObjectItem(s, "tracks"), "items"));
    cJSON_AddItemToObject(o, "tracks", ql_json(&ql));
    free(ql.v);
    cJSON_AddItemToObject(o, "albums", map_json(cJSON_GetObjectItem(cJSON_GetObjectItem(s, "releases"), "items"), alb_json, 12));
    cJSON_AddItemToObject(o, "artists", map_json(cJSON_GetObjectItem(cJSON_GetObjectItem(s, "artists"), "items"), art_json, 12));
    cJSON_AddItemToObject(o, "playlists", map_json(cJSON_GetObjectItem(cJSON_GetObjectItem(s, "playlists"), "items"), pl_json, 12));
    cJSON_AddBoolToObject(o, "corrected", 0);
    cJSON_AddStringToObject(o, "text", q);
    cJSON_Delete(root);
    send_obj(r, o);
}

static void h_album(req_t *r)
{
    char id[32], err[300];
    if (!prm(r, "id", id, sizeof id) || !all_digits(id)) { send_fail(r->fd, 400, "нужен id альбома"); return; }
    cJSON *root, *data = gql("getReleases",
        "query getReleases($ids: [ID!]!) { getReleases(ids: $ids) { " RELEASE_F " tracks { " TRACK_F " } } }",
        id_vars(id), &root, err, sizeof err);
    cJSON *rel = cJSON_GetArrayItem(cJSON_GetObjectItem(data, "getReleases"), 0);
    if (!cJSON_IsObject(rel)) { cJSON_Delete(root); send_fail(r->fd, data ? 404 : 502, data ? "нет такого альбома" : err); return; }
    qlist_t ql = {0};
    ql_arr(&ql, cJSON_GetObjectItem(rel, "tracks"));
    cJSON *o = alb_json(rel);                        /* id, title, artist, year, cover, n */
    cJSON_AddItemToObject(o, "tracks", ql_json(&ql));
    free(ql.v);
    char seed[48];
    snprintf(seed, sizeof seed, "album:%s", id);    /* радио по альбому — /wave */
    cJSON_AddStringToObject(o, "seed", seed);
    cJSON_Delete(root);
    send_obj(r, o);
}

static void h_artist(req_t *r)
{
    char id[32], err[300];
    if (!prm(r, "id", id, sizeof id) || !all_digits(id)) { send_fail(r->fd, 400, "нужен id исполнителя"); return; }
    cJSON *root, *data = gql("getArtists",
        "query getArtists($ids: [ID!]!) { getArtists(ids: $ids) { id title image { src } "
        "popularTracks(limit: 50) { " TRACK_F " } releases(limit: 100) { " RELEASE_F " } } }",
        id_vars(id), &root, err, sizeof err);
    cJSON *a = cJSON_GetArrayItem(cJSON_GetObjectItem(data, "getArtists"), 0);
    if (!cJSON_IsObject(a)) { cJSON_Delete(root); send_fail(r->fd, data ? 404 : 502, data ? "нет такого исполнителя" : err); return; }
    cJSON *o = art_json(a);                          /* id, name, cover */
    qlist_t ql = {0};
    ql_arr(&ql, cJSON_GetObjectItem(a, "popularTracks"));
    cJSON_AddItemToObject(o, "tracks", ql_json(&ql));
    free(ql.v);
    cJSON_AddItemToObject(o, "albums", map_json(cJSON_GetObjectItem(a, "releases"), alb_json, 0));
    char seed[48];
    snprintf(seed, sizeof seed, "artist:%s", id);   /* радио по исполнителю — /wave */
    cJSON_AddStringToObject(o, "seed", seed);
    cJSON_Delete(root);
    send_obj(r, o);
}

/* ?kind= (как у ymusicd; uid не нужен) или ?id= */
static void h_playlist(req_t *r)
{
    char id[32], err[300];
    if ((!prm(r, "kind", id, sizeof id) || !id[0]) && !prm(r, "id", id, sizeof id)) id[0] = 0;
    if (!all_digits(id)) { send_fail(r->fd, 400, "нужен kind (id плейлиста)"); return; }
    cJSON *root, *data = gql("getShortPlaylist", "query getShortPlaylist($ids: [ID!]!) { getPlaylists(ids: $ids) { id title image { src } } }",
                             id_vars(id), &root, err, sizeof err);
    cJSON *p = cJSON_GetArrayItem(cJSON_GetObjectItem(data, "getPlaylists"), 0);
    if (!cJSON_IsObject(p)) { cJSON_Delete(root); send_fail(r->fd, data ? 404 : 502, data ? "нет такого плейлиста" : err); return; }
    cJSON *o = pl_json(p);                           /* uid, kind, title, n, owner, cover */
    cJSON_Delete(root);
    qlist_t ql = {0};
    for (int off = 0; off < MAX_LIST; off += 100) {  /* по 100, пока не кончатся */
        cJSON *v = cJSON_CreateObject();
        cJSON_AddStringToObject(v, "id", id);
        cJSON_AddNumberToObject(v, "limit", 100);
        cJSON_AddNumberToObject(v, "offset", off);
        data = gql("getPlaylistTracks",
                   "query getPlaylistTracks($id: ID!, $limit: Int, $offset: Int) "
                   "{ playlistTracks(id: $id, limit: $limit, offset: $offset) { " TRACK_F " } }",
                   v, &root, err, sizeof err);
        cJSON *items = cJSON_GetObjectItem(data, "playlistTracks");
        int got = cJSON_GetArraySize(items);
        ql_arr(&ql, items);
        cJSON_Delete(root);
        if (!data) {
            if (!ql.n) { free(ql.v); cJSON_Delete(o); send_fail(r->fd, 502, err); return; }
            break;                                   /* что успели — отдать */
        }
        if (got < 100) break;
    }
    cJSON_ReplaceItemInObject(o, "n", cJSON_CreateNumber(ql.n));
    cJSON_AddItemToObject(o, "tracks", ql_json(&ql));
    free(ql.v);
    send_obj(r, o);
}

/* POST: поставить треки (ids=id,... — «:альбом» после id можно, он не нужен) — заменить очередь и
 * играть с start, или append=1 */
static void h_queue_post(req_t *r)
{
    size_t sz = (r->query ? strlen(r->query) : 0) + (r->body ? strlen(r->body) : 0) + 1;
    char *list = malloc(sz), v[16], err[300];
    if (!list || !prm(r, "ids", list, sz) || !list[0]) { free(list); send_fail(r->fd, 400, "нужен ids=id,..."); return; }
    int start = prm(r, "start", v, sizeof v) ? atoi(v) : 0, append = prm(r, "append", v, sizeof v) && atoi(v) > 0;
    char (*ids)[64] = calloc(MAX_LIST, sizeof *ids);
    int n = 0;
    char *sp = NULL;
    for (char *tok = strtok_r(list, ", ", &sp); ids && tok && n < MAX_LIST; tok = strtok_r(NULL, ", ", &sp)) {
        if (strlen(tok) >= sizeof ids[0] || strspn(tok, "0123456789:") != strlen(tok) || !isdigit((unsigned char)*tok)) {
            free(list); free(ids);
            send_fail(r->fd, 400, "ids: числа через запятую");
            return;
        }
        snprintf(ids[n++], sizeof ids[0], "%.*s", (int)strcspn(tok, ":"), tok);
    }
    free(list);
    if (start < 0 || start >= n) start = 0;
    qlist_t ql = {0};
    if (!ids || tracks_by_ids(ids, n, &ql, err, sizeof err)) {
        free(ids); free(ql.v);
        send_fail(r->fd, 502, ids ? err : "нет памяти");
        return;
    }
    /* Звук может не вернуть часть треков: start — по id выбранного */
    int s = 0;
    for (int i = 0; i < ql.n; i++) if (!strcmp(ql.v[i].tid, ids[start])) { s = i; break; }
    free(ids);
    int k = queue_play(ql.v, ql.n, s, append, NULL, NULL, NULL, err, sizeof err);
    free(ql.v);
    if (k < 0) { send_fail(r->fd, k == -2 ? 503 : 400, err); return; }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "added", k);
    send_obj(r, o);
}

/* ---------- волна ---------- */
/* Личная волна — personalWaveContent (как в zvuk-swift: waveSrc AMAZME, настроение по середине);
 * радио по альбому, исполнителю, треку, плейлисту — recommenderRadio с курсором. Сессии нет,
 * отзывы — только личной волне (ниже). Радио: когда треков волны после текущего меньше WAVE_LOW,
 * сторож дописывает партию в конец очереди. Личная волна — по треку, как сайт (playerWidget,
 * _loadMore: first 2 в пустую очередь, дальше 1): впереди держится PW_AHEAD треков, на каждой смене
 * трека дописывается недостающее вместе с отзывом о прошедшем. На партии по 10 Звук отвечал
 * целыми партиями из одного «Мне нравится». Треки волны в очереди: sid "zvuk", seed — откуда она, batch — курсор радио */
#define WAVE_PERSONAL   "user:onyourwave"
#define WAVE_BATCH      10
#define WAVE_LOW        3
#define PW_AHEAD        2                    /* треков личной волны впереди текущего */
#define WAVE_KEEP       100                  /* сыгранного в очереди после чистки */
#define WAVE_KEEP_MAX   300                  /* чистка, когда сыграно больше */

/* seed радио -> тип для recommenderRadio и id; NULL — не радио */
static const char *radio_type(const char *seed, const char **id)
{
    static const struct { const char *pre, *type; } m[] = {
        { "album:", "RELEASE" }, { "artist:", "ARTIST" }, { "track:", "TRACK" }, { "playlist:", "PLAYLIST" },
    };
    for (size_t i = 0; i < sizeof m / sizeof m[0]; i++) {
        size_t l = strlen(m[i].pre);
        if (!strncmp(seed, m[i].pre, l) && all_digits(seed + l)) { *id = seed + l; return m[i].type; }
    }
    return NULL;
}

/* Отзыв личной волне — как сайт (playerWidget, _sendTrackFeedback): после каждого трека волны
 * personalWaveContent с contentInput { trackId, trackDuration, playDuration, isSkipped,
 * userReaction LIKED — трек в коллекции | DISLIKED — в скрытые }. Когда нужна партия, отзыв
 * едет в её запросе, иначе отдельно с first 0 (треков не присылают) */
typedef struct { char tid[32]; int dur, played, skipped; } fb_t;

#define LIKED_TTL       600                  /* с: коллекцию перечитать не чаще */
static struct { char (*id)[32]; int n; double t; char dis[32]; } g_lk;
static pthread_mutex_t g_lk_mx = PTHREAD_MUTEX_INITIALIZER;

/* id треков коллекции — заново; при ошибке остаются старые, следующая попытка через LIKED_TTL */
static void liked_load(void)
{
    char err[300];
    cJSON *it, *root, *data = gql("userTracks", "query userTracks { collection { tracks { id } } }",
                                  cJSON_CreateObject(), &root, err, sizeof err);
    cJSON *lt = cJSON_GetObjectItem(cJSON_GetObjectItem(data, "collection"), "tracks");
    int n = cJSON_GetArraySize(lt), k = 0;
    char (*ids)[32] = data ? calloc((size_t)n + 1, sizeof *ids) : NULL;
    if (ids) cJSON_ArrayForEach(it, lt) {
        if (k >= n) break;
        jtxt(cJSON_GetObjectItem(it, "id"), ids[k], sizeof ids[0]);
        if (ids[k][0]) k++;
    }
    cJSON_Delete(root);
    pthread_mutex_lock(&g_lk_mx);
    if (ids) { free(g_lk.id); g_lk.id = ids; g_lk.n = k; }
    g_lk.t = mono_now();
    pthread_mutex_unlock(&g_lk_mx);
    if (ids) logm(1, "коллекция: %d треков", k);
    else logm(0, "коллекция: %s", err);
}

static int liked_has(const char *tid)
{
    pthread_mutex_lock(&g_lk_mx);
    int stale = !g_lk.t || mono_now() - g_lk.t > LIKED_TTL, r = 0;
    pthread_mutex_unlock(&g_lk_mx);
    if (stale) liked_load();
    pthread_mutex_lock(&g_lk_mx);
    for (int i = 0; i < g_lk.n && !r; i++) r = !strcmp(g_lk.id[i], tid);
    pthread_mutex_unlock(&g_lk_mx);
    return r;
}

/* /like — сразу в кэш коллекции; /dislike — запомнить для отзыва */
static void react_set(const char *tid, int like)
{
    pthread_mutex_lock(&g_lk_mx);
    if (!like) snprintf(g_lk.dis, sizeof g_lk.dis, "%s", tid);
    else if (g_lk.t) {
        char (*nv)[32] = realloc(g_lk.id, ((size_t)g_lk.n + 1) * sizeof *nv);
        if (nv) { g_lk.id = nv; snprintf(g_lk.id[g_lk.n++], sizeof nv[0], "%s", tid); }
    }
    pthread_mutex_unlock(&g_lk_mx);
}

static cJSON *fb_json(const fb_t *f)
{
    cJSON *o = cJSON_CreateObject();
    pthread_mutex_lock(&g_lk_mx);
    int dis = !strcmp(g_lk.dis, f->tid);
    pthread_mutex_unlock(&g_lk_mx);
    int liked = !dis && liked_has(f->tid);
    cJSON_AddStringToObject(o, "trackId", f->tid);
    cJSON_AddNumberToObject(o, "trackDuration", f->dur);
    cJSON_AddNumberToObject(o, "playDuration", f->played);
    cJSON_AddBoolToObject(o, "isSkipped", f->skipped);
    if (dis || liked) cJSON_AddStringToObject(o, "userReaction", dis ? "DISLIKED" : "LIKED");
    logm(1, "волна: отзыв %s %d/%d с%s%s", f->tid, f->played, f->dur, f->skipped ? ", пропущен" : "",
         dis ? ", DISLIKED" : liked ? ", LIKED" : "");
    return o;
}

#define PW_QUERY "query getPersonalWave($contentInput: PersonalWaveContentInput, $first: PositiveInt!, " \
                 "$options: PersonalWaveOptions, $waveSrc: MagicSource) { personalWaveContent(contentInput: " \
                 "$contentInput, first: $first, options: $options, waveSrc: $waveSrc) { " TRACK_F " } }"

/* переменные личной волны — как у сайта: настроение по середине, популярность — /popular */
static cJSON *pw_vars(int first, const fb_t *fb)
{
    char pb[16];
    cJSON *v = cJSON_CreateObject(), *op = cJSON_AddObjectToObject(v, "options");
    get_popular(pb, sizeof pb);
    if (!strcmp(pb, "mid")) cJSON_AddNullToObject(op, "popular");
    else cJSON_AddNumberToObject(op, "popular", !strcmp(pb, "high"));
    cJSON_AddStringToObject(op, "mood", "energy:0.5,fun:0.5");
    cJSON_AddNumberToObject(v, "first", first);
    cJSON_AddStringToObject(v, "waveSrc", "AMAZME");
    if (fb) cJSON_AddItemToObject(v, "contentInput", fb_json(fb));
    return v;
}

/* отзыв без партии */
static void *wave_fb_thread(void *arg)
{
    fb_t *f = arg;
    char err[300];
    cJSON *root;
    if (!gql("getPersonalWave", PW_QUERY, pw_vars(0, f), &root, err, sizeof err)) logm(0, "волна: отзыв: %s", err);
    cJSON_Delete(root);
    free(f);
    return NULL;
}

/* партия волны seed — в ql; cursor — курсор радио (берётся и обновляется); n — треков личной
 * волны; fb — отзыв личной волне */
static int wave_batch(const char *seed, long *cursor, int n, const fb_t *fb, qlist_t *ql, char *err, size_t esz)
{
    const char *id = NULL, *type = radio_type(seed, &id);
    cJSON *root, *data, *v = cJSON_CreateObject();
    if (type) {
        cJSON_AddStringToObject(v, "id", id);
        cJSON_AddStringToObject(v, "type", type);
        cJSON_AddNumberToObject(v, "limit", WAVE_BATCH * 2);
        cJSON_AddNumberToObject(v, "cursor", *cursor);
        data = gql("getRadioByEntity",
                   "query getRadioByEntity($id: ID!, $type: RecommenderRadioEntityType!, $limit: NonNegativeInt!, "
                   "$cursor: NonNegativeInt) { recommenderRadio(onEntity: { id: $id, type: $type }, first: $limit, "
                   "cursor: $cursor) { cursor tracks { " TRACK_F " } } }",
                   v, &root, err, esz);
        cJSON *rr = cJSON_GetObjectItem(data, "recommenderRadio"), *tr = cJSON_GetObjectItem(rr, "tracks");
        cJSON *c = cJSON_GetObjectItem(rr, "cursor");
        ql_arr(ql, tr);
        *cursor = cJSON_IsNumber(c) ? (long)c->valuedouble : *cursor + cJSON_GetArraySize(tr);
    } else {
        cJSON_Delete(v);
        data = gql("getPersonalWave", PW_QUERY, pw_vars(n > 0 ? n : 1, fb), &root, err, esz);
        ql_arr(ql, cJSON_GetObjectItem(data, "personalWaveContent"));
    }
    cJSON_Delete(root);
    if (!data) return -1;
    if (!ql->n) { snprintf(err, esz, "Звук не прислал треков волны"); return -1; }
    return 0;
}

/* POST seed=user:onyourwave (по умолчанию) | album:<id> | artist:<id> | track:<id> | playlist:<id> */
static void h_wave(req_t *r)
{
    char seed[160] = "", err[300], cur[32];
    const char *id;
    if (!prm(r, "seed", seed, sizeof seed) || !seed[0]) snprintf(seed, sizeof seed, WAVE_PERSONAL);
    if (strcmp(seed, WAVE_PERSONAL) && !radio_type(seed, &id)) {
        send_fail(r->fd, 400, "seed: user:onyourwave | album:<id> | artist:<id> | track:<id> | playlist:<id>");
        return;
    }
    if (need_token(r)) return;
    long cursor = 0;
    qlist_t ql = {0};
    if (wave_batch(seed, &cursor, PW_AHEAD, NULL, &ql, err, sizeof err)) { free(ql.v); send_fail(r->fd, 502, err); return; }
    snprintf(cur, sizeof cur, "%ld", cursor);
    int k = queue_play(ql.v, ql.n, 0, 0, "zvuk", cur, seed, err, sizeof err);
    free(ql.v);
    if (k < 0) { send_fail(r->fd, k == -2 ? 503 : 400, err); return; }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "added", k);
    send_obj(r, o);
}

typedef struct { char seed[160]; long cursor; fb_t fb; int has_fb; } refill_t;
static volatile int g_refill;                        /* дописывание идёт — под g_pl_mx */

/* треков волны в очереди после звучащего, если звучит волна seed; -1 — звучит другое. Под g_pl_mx */
static int wave_left(const char *seed)
{
    int a = q_idx(g_pl.aud), left = 0;
    if (a < 0 || strcmp(g_pl.q[a].seed, seed)) return -1;
    for (int j = a + 1; j < g_pl.n; j++) left += g_pl.q[j].sid[0] != 0;
    return left;
}

/* партия волны — в конец очереди, без повторов из недавнего. Личная волна — сколько не хватает
 * до PW_AHEAD: может прислать одни повторы, а пока ждали ответа, трек могли пропустить */
static void *wave_refill(void *arg)
{
    refill_t *w = arg;
    char err[300];
    int pw = !strcmp(w->seed, WAVE_PERSONAL), added = 0;
    for (int tries = 0; tries < 3; tries++) {
        int need = 0;
        if (pw) {
            pthread_mutex_lock(&g_pl_mx);
            int left = wave_left(w->seed);
            pthread_mutex_unlock(&g_pl_mx);
            if (left < 0 || (need = PW_AHEAD - left) <= 0) break;
        } else if (added) break;
        qlist_t ql = {0};
        int bad = wave_batch(w->seed, &w->cursor, need, w->has_fb ? &w->fb : NULL, &ql, err, sizeof err);
        w->has_fb = 0;                               /* отзыв — один раз, с первой попыткой */
        if (bad) {
            logm(0, "волна: %s", err);
            free(ql.v);
            break;
        }
        pthread_mutex_lock(&g_pl_mx);
        int a = q_idx(g_pl.aud), m = 0;
        if (a >= 0 && !strcmp(g_pl.q[a].seed, w->seed)) {   /* та же волна ещё играет */
            int from = g_pl.n > 200 ? g_pl.n - 200 : 0;
            for (int i = 0; i < ql.n; i++) {
                int dup = !ql.v[i].ok;
                for (int j = from; j < g_pl.n && !dup; j++) dup = !strcmp(g_pl.q[j].t.tid, ql.v[i].tid);
                for (int j = 0; j < m && !dup; j++) dup = !strcmp(ql.v[j].tid, ql.v[i].tid);
                if (!dup) ql.v[m++] = ql.v[i];
            }
            char cur[32];
            snprintf(cur, sizeof cur, "%ld", w->cursor);
            added = m ? q_add(ql.v, m, "zvuk", cur, w->seed) : 0;
            if (a > WAVE_KEEP_MAX) {                 /* очередь не растёт бесконечно */
                int k = a - WAVE_KEEP;
                memmove(g_pl.q, g_pl.q + k, (size_t)(g_pl.n - k) * sizeof *g_pl.q);
                g_pl.n -= k;
            }
            logm(1, "волна %s: партия %d (прислано %d)", w->seed, added, ql.n);
        } else {
            tries = 3;                               /* волну сменили — не нужно */
        }
        pthread_mutex_unlock(&g_pl_mx);
        free(ql.v);
    }
    fb_t *f;
    if (w->has_fb && (f = malloc(sizeof *f))) {     /* партия не понадобилась — отзыв отдельно */
        *f = w->fb;
        wave_fb_thread(f);
    }
    pthread_mutex_lock(&g_pl_mx);
    g_refill = 0;
    pthread_mutex_unlock(&g_pl_mx);
    free(w);
    return NULL;
}

/* поток без ожидания; 0 — запущен */
static int zv_spawn(void *(*fn)(void *), void *arg)
{
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 256 * 1024);
    int r = pthread_create(&th, &at, fn, arg);
    pthread_attr_destroy(&at);
    return r;
}

/* Сторож: зазвучала другая песня — соседи в память; ушли с трека личной волны — отзыв о нём;
 * трек волны и после него в очереди меньше WAVE_LOW (личной — PW_AHEAD) треков волны — дописать
 * партию (с отзывом) */
static void *zv_watch(void *arg)
{
    (void)arg;
    long seen = -2;
    struct { char tid[32]; double dur, pos, pos_t; int playing; } cur = { "" };   /* трек личной волны */
    pthread_mutex_lock(&g_pl_mx);
    for (;;) {
        long id = g_pl.aud;
        double now = mono_now();
        if (id == seen) {
            if (cur.tid[0]) { cur.pos = pl_el(); cur.pos_t = now; cur.playing = g_pl.state == PS_PLAY; }
            cond_wait_ms(&g_ev_cv, &g_pl_mx, 5000);
            continue;
        }
        seen = id;
        fb_t *fb = NULL;
        if (cur.tid[0] && (fb = calloc(1, sizeof *fb))) {
            /* место при смене: последнее известное плюс время игры с тех пор (паузы — мимо) */
            double pos = cur.pos + (cur.playing ? now - cur.pos_t : 0);
            if (cur.dur > 0 && pos > cur.dur) pos = cur.dur;
            int fin = cur.dur <= 0 || pos >= cur.dur - 5;
            snprintf(fb->tid, sizeof fb->tid, "%s", cur.tid);
            fb->dur = (int)(cur.dur + 0.5);
            fb->played = fin ? fb->dur : (int)(pos + 0.5);
            fb->skipped = !fin;
        }
        cur.tid[0] = 0;
        int i = q_idx(id);
        refill_t *w = NULL;
        if (i >= 0) {
            const qent_t *e = &g_pl.q[i];
            if (e->sid[0] && !strcmp(e->seed, WAVE_PERSONAL)) {
                snprintf(cur.tid, sizeof cur.tid, "%s", e->t.tid);
                cur.dur = g_pl.dur > 0 ? g_pl.dur : e->t.dur;
                cur.pos = pl_el();
                cur.pos_t = now;
                cur.playing = g_pl.state == PS_PLAY;
            }
            int left = 0, low = strcmp(e->seed, WAVE_PERSONAL) ? WAVE_LOW : PW_AHEAD;
            for (int j = i + 1; j < g_pl.n; j++) left += g_pl.q[j].sid[0] != 0;
            if (e->sid[0] && left < low && !g_refill && (w = calloc(1, sizeof *w))) {
                const qent_t *last = e;
                for (int j = i + 1; j < g_pl.n; j++) if (!strcmp(g_pl.q[j].seed, last->seed)) last = &g_pl.q[j];
                snprintf(w->seed, sizeof w->seed, "%s", last->seed);
                w->cursor = atol(last->batch);
                if (fb && !strcmp(w->seed, WAVE_PERSONAL)) { w->fb = *fb; w->has_fb = 1; free(fb); fb = NULL; }
                g_refill = 1;
            }
        }
        pthread_mutex_unlock(&g_pl_mx);
        if (i >= 0) prefetch_around(id);
        if (fb && zv_spawn(wave_fb_thread, fb)) free(fb);
        if (w && zv_spawn(wave_refill, w)) {
            free(w);
            pthread_mutex_lock(&g_pl_mx);
            g_refill = 0;
            pthread_mutex_unlock(&g_pl_mx);
        }
        pthread_mutex_lock(&g_pl_mx);
    }
    return NULL;
}

/* like — в коллекцию; dislike — в скрытые (Звук его больше не предлагает) и следующий трек */
static void h_like(req_t *r)
{
    char id[32], err[300];
    int like = !strcmp(r->path, "/like");
    if (!prm(r, "id", id, sizeof id) || !all_digits(id)) { send_fail(r->fd, 400, "нужен id трека"); return; }
    if (need_token(r)) return;
    cJSON *v = cJSON_CreateObject();
    cJSON_AddStringToObject(v, "id", id);
    cJSON_AddStringToObject(v, "type", "track");
    cJSON *root, *data = like
        ? gql("addItemToCollection", "mutation addItemToCollection($id: ID, $type: CollectionItemType) "
              "{ collection { addItem(id: $id, type: $type) } }", v, &root, err, sizeof err)
        : gql("addItemToHidden", "mutation addItemToHidden($id: ID!, $type: CollectionItemType!) "
              "{ hidden_collection { addItem(id: $id, type: $type) } }", v, &root, err, sizeof err);
    cJSON_Delete(root);
    if (!data) { send_fail(r->fd, 502, err); return; }
    react_set(id, like);                             /* отзыв волне при уходе с трека */
    if (!like) {
        pthread_mutex_lock(&g_pl_mx);
        int i = q_idx(g_pl.aud);
        if (i >= 0 && !strcmp(g_pl.q[i].t.tid, id)) {
            if (i + 1 < g_pl.n) pl_go(i + 1, 0, PS_PLAY);
            else pl_stop();
        }
        pthread_mutex_unlock(&g_pl_mx);
    }
    send_ok(r->fd, NULL);
}

/* перед командой пульта: Звуку сообщать нечего */
static void prov_ctl(const char *c, long to)
{
    (void)c; (void)to;
}

static const route_t g_routes[] = {
    { "/",         h_index,    "этот список" },
    { "/status",   h_status,   "версия, вход (token, login), качество, oauth — страница с токеном" },
    { "/login",    h_login,    "POST token=<токен или страница zvuk.com/api/tiny/profile целиком>" },
    { "/logout",   h_logout,   "POST: удалить токен" },
    { "/quality",  h_quality,  "POST q=lossless|hq|nq (FLAC | MP3 320 | MP3 128)" },
    { "/popular",  h_popular,  "POST v=low|mid|high — популярность личной волны (редкое | как есть | популярное)" },
    { "/home",     h_home,     "плейлисты, «Плейлисты для вас»" },
    { "/likes",    h_likes,    "«Мне нравится»" },
    { "/search",   h_search,   "?q=" },
    { "/album",    h_album,    "?id=" },
    { "/artist",   h_artist,   "?id=" },
    { "/playlist", h_playlist, "?kind=<id>" },
    { "/now",      h_now,      "что играет" },
    { "/queue",    NULL,       "GET ?before=5&after=10 — соседи текущей; POST ids=id,...&start=N[&append=1]" },
    { "/wave",     h_wave,     "POST seed=user:onyourwave (личная волна) | album:<id> | artist:<id> | track:<id> | playlist:<id> (радио)" },
    { "/like",     h_like,     "POST id=" },
    { "/dislike",  h_like,     "POST id= — в скрытые и следующий трек" },
    { "/next",     h_ctl,      "" },
    { "/prev",     h_ctl,      "" },
    { "/toggle",   h_ctl,      "пауза / игра" },
    { "/play",     h_ctl,      "?pos=N — песня очереди" },
    { "/pause",    h_ctl,      "" },
    { "/stop",     h_ctl,      "" },
    { "/seek",     h_ctl,      "?t=<сек> — с начала трека | ?d=<±сек> — от текущего места" },
};

static void usage(void)
{
    fprintf(stderr,
        "zvukd " ZV_VERSION " — Звук: плеер и API для приложения на ПК\n"
        "  -l адрес     слушать (0.0.0.0)\n"
        "  -p порт      (6602)\n"
        "  -t файл      токен X-Auth-Token (/var/lib/zvuk/token)\n"
        "  -q файл      качество lossless|hq|nq (/var/lib/zvuk/quality)\n"
        "  -d устройство ALSA (default)\n"
        "  -c папка     служебные файлы (/tmp/zvuk)\n"
        "  -a URL       адрес Звука (https://zvuk.com)\n"
        "  -v           подробный журнал\n");
}

int main(int argc, char **argv)
{
    int o;
    while ((o = getopt(argc, argv, "l:p:t:q:d:c:a:vh")) != -1) {
        switch (o) {
        case 'l': g_listen = optarg; break;
        case 'p': g_port = atoi(optarg); break;
        case 't': g_token_f = optarg; break;
        case 'q': g_qual_f = optarg; break;
        case 'd': g_dev = optarg; break;
        case 'c': g_cover_d = optarg; break;
        case 'a': g_base = optarg; break;
        case 'v': g_verbose = 1; break;
        default: usage(); return o == 'h' ? 0 : 1;
        }
    }
    logm(0, "версия %s, %s:%d, API %s", ZV_VERSION, g_listen, g_port, g_base);
    return core_run(g_routes, sizeof g_routes / sizeof g_routes[0], zv_watch);
}
