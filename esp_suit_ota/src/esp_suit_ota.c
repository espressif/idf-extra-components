/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>
#include <ctype.h>
#include <strings.h>
#include "suit_priv.h"
#include "esp_ota_ops.h"

static const char *TAG = SUIT_TAG;

ESP_EVENT_DEFINE_BASE(ESP_SUIT_OTA_EVENT);

#define LOCK(ctx)    xSemaphoreTakeRecursive((ctx)->lock, portMAX_DELAY)
#define UNLOCK(ctx)  xSemaphoreGiveRecursive((ctx)->lock)

/* ---------- events ---------- */

void suit_post_event(esp_suit_ota_event_id_t id, const void *data, size_t len)
{
    TickType_t ticks = CONFIG_ESP_SUIT_OTA_EVENT_POST_TIMEOUT < 0 ? portMAX_DELAY
                       : pdMS_TO_TICKS(CONFIG_ESP_SUIT_OTA_EVENT_POST_TIMEOUT);
    esp_err_t err = esp_event_post(ESP_SUIT_OTA_EVENT, id, data, len, ticks);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "event %d not posted: %s", (int)id, esp_err_to_name(err));
    }
}

void suit_post_abort(esp_err_t err, uint8_t phase, size_t component)
{
    esp_suit_ota_event_abort_t ev = {
        .err = err,
        .phase = phase,
        .component = component == SIZE_MAX ? SUIT_COMPONENT_NONE : (uint8_t)component,
    };
    suit_post_event(ESP_SUIT_OTA_EVENT_ABORTED, &ev, sizeof(ev));
}

/* ---------- transport ---------- */

/* the scheme of a URI, or 0 when it has none */
static size_t scheme_len(const char *url)
{
    size_t i = 0;
    while (url[i] != '\0' && url[i] != ':' && url[i] != '/' && url[i] != '#' && url[i] != '?') {
        i++;
    }
    return url[i] == ':' ? i : 0;
}

/* the URI scheme, n characters long, is this one (any case) */
static bool scheme_is(const char *url, size_t n, const char *scheme)
{
    return n == strlen(scheme) && strncasecmp(url, scheme, n) == 0;
}

/* which registered getter a URI names */
static esp_suit_ota_mode_t mode_of(const char *url)
{
    size_t n = scheme_len(url);
    if (scheme_is(url, n, "https") || scheme_is(url, n, "http")) {
        return ESP_SUIT_MODE_HTTPS;
    }
    if (scheme_is(url, n, "ble")) {
        return ESP_SUIT_MODE_BLE;
    }
    return ESP_SUIT_MODE_CUSTOM;
}

static esp_suit_ota_getter_t *getter_for(esp_suit_ota_transport_t *t, esp_suit_ota_mode_t mode)
{
    switch (mode) {
    case ESP_SUIT_MODE_BLE:    return &t->ble;
    case ESP_SUIT_MODE_CUSTOM: return &t->custom;
    default:                   return &t->https;
    }
}

esp_err_t esp_suit_ota_transport_get(esp_suit_ota_transport_t *t, uint8_t *buf, size_t cap, size_t *out_len)
{
    if (out_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_len = 0;
    if (t == NULL) {
        return ESP_ERR_SUIT_OTA_NO_TRANSPORT;
    }
    if (t->done) {
        return ESP_OK;
    }
    if (buf == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_suit_ota_getter_t *g = getter_for(t, t->mode);
    if (g->get == NULL) {
        return ESP_ERR_SUIT_OTA_NO_TRANSPORT;
    }
    size_t n = 0;
    esp_err_t err = g->get(t, &g->state, buf, cap, &n);
    if (err != ESP_OK) {
        return err;
    }
    if (n > cap) {
        ESP_LOGE(TAG, "the getter reported %u bytes for a %u-byte buffer", (unsigned)n, (unsigned)cap);
        return ESP_ERR_INVALID_SIZE;
    }
    *out_len = n;
    return ESP_OK;
}

void suit_close_getters(esp_suit_ota_transport_t *t)
{
    if (t == NULL) {
        return;
    }
    esp_suit_ota_getter_t *all[] = { &t->https, &t->ble, &t->custom };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (all[i]->close != NULL && all[i]->state != NULL) {
            all[i]->close(all[i]->state);
            all[i]->state = NULL;
        }
    }
}

/* RFC 3986 section 5.2.4, in place on a path that starts at p */
static void remove_dot_segments(char *p)
{
    char *in = p, *out = p;
    while (*in != '\0') {
        if (strncmp(in, "../", 3) == 0) {                          /* A */
            in += 3;
        } else if (strncmp(in, "./", 2) == 0) {
            in += 2;
        } else if (strncmp(in, "/./", 3) == 0) {                   /* B */
            in += 2;
        } else if (strcmp(in, "/.") == 0) {
            in[1] = '\0';
        } else if (strncmp(in, "/../", 4) == 0 || strcmp(in, "/..") == 0) {   /* C */
            if (in[3] == '\0') {
                in += 2;
                *in = '/';
            } else {
                in += 3;
            }
            while (out > p && *--out != '/') {
            }
        } else if (strcmp(in, ".") == 0 || strcmp(in, "..") == 0) {           /* D */
            break;
        } else {                                                    /* E */
            do {
                *out++ = *in++;
            } while (*in != '\0' && *in != '/');
        }
    }
    *out = '\0';
}

/*
 * RFC 3986 section 5.2: a reference with a scheme is taken as it is; otherwise it is merged with
 * the base (the manifest's URL), and dot segments are removed from the path. The base's fragment
 * never carries over, and its query only to an empty or fragment-only reference. A network-path
 * reference "//host/x" keeps only the base's scheme.
 */
esp_err_t suit_resolve_uri(const char *base, const char *uri, char *out, size_t cap)
{
    if (base == NULL || uri == NULL || out == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (scheme_len(uri) > 0) {
        return strlcpy(out, uri, cap) < cap ? ESP_OK : ESP_ERR_SUIT_OTA_SIZE;
    }
    size_t sl = scheme_len(base);
    size_t auth_start = sl > 0 ? sl + 1 : 0;           /* after "scheme:" */
    size_t auth_end = auth_start;
    bool has_auth = strncmp(base + auth_start, "//", 2) == 0;
    if (has_auth) {
        auth_end = auth_start + 2 + strcspn(base + auth_start + 2, "/?#");
    }
    size_t path_end = auth_end + strcspn(base + auth_end, "?#");
    size_t keep;                                       /* base bytes kept in front of the reference */
    bool add_slash = false;
    if (uri[0] == '\0' || uri[0] == '#') {
        keep = path_end + strcspn(base + path_end, "#");   /* the whole base, query kept, fragment not */
    } else if (strncmp(uri, "//", 2) == 0) {
        keep = auth_start;
    } else if (uri[0] == '/') {
        keep = auth_end;
    } else if (uri[0] == '?') {
        keep = path_end;
    } else {
        /* merge: the base path up to its last '/', or "/" after an authority with no path */
        keep = auth_end;
        for (size_t k = path_end; k > auth_end; k--) {
            if (base[k - 1] == '/') {
                keep = k;
                break;
            }
        }
        add_slash = (keep == auth_end && has_auth);
    }
    size_t ulen = strlen(uri);
    if (keep + (add_slash ? 1 : 0) + ulen + 1 > cap) {
        return ESP_ERR_SUIT_OTA_SIZE;
    }
    memcpy(out, base, keep);
    size_t pos = keep;
    if (add_slash) {
        out[pos++] = '/';
    }
    memcpy(out + pos, uri, ulen + 1);
    /* dot segments go from the path only: it starts after the authority and ends at '?' or '#' */
    size_t path_at = auth_end;
    if (strncmp(uri, "//", 2) == 0) {
        path_at = keep + 2 + strcspn(out + keep + 2, "/?#");
    }
    size_t qpos = path_at + strcspn(out + path_at, "?#");
    char tail[SUIT_URI_MAX];
    if (strlcpy(tail, out + qpos, sizeof(tail)) >= sizeof(tail)) {
        return ESP_ERR_SUIT_OTA_SIZE;
    }
    out[qpos] = '\0';
    remove_dot_segments(out + path_at);
    if (strlcat(out, tail, cap) >= cap) {
        return ESP_ERR_SUIT_OTA_SIZE;
    }
    return ESP_OK;
}

static esp_err_t redirect_to(struct esp_suit_ota_ctx *ctx, size_t index)
{
    suit_component_t *c = &ctx->comp[index];
    esp_suit_ota_transport_t *t = ctx->t;
    if (t->manifest_url[0] != '\0') {
        /* the manifest came from somewhere else after redirects: that is the base (RFC 3986 5.1.3) */
        strlcpy(ctx->base_url, t->manifest_url, sizeof(ctx->base_url));
        t->manifest_url[0] = '\0';
    }
    esp_err_t err = suit_resolve_uri(ctx->base_url, c->uri, ctx->url_buf, sizeof(ctx->url_buf));
    if (err != ESP_OK) {
        return err;
    }
    esp_suit_ota_mode_t mode = mode_of(ctx->url_buf);     /* the scheme of the URI names the link */
    if (getter_for(t, mode)->get == NULL) {
        ESP_LOGE(TAG, "no getter registered for %s", ctx->url_buf);
        return ESP_ERR_SUIT_OTA_NO_TRANSPORT;
    }
    err = suit_stream_open(ctx, index);
    if (err != ESP_OK) {
        return err;
    }
    if (mode != t->mode) {
        suit_close_getters(t);             /* another link: let the open one go */
        t->mode = mode;
    }
    t->url = ctx->url_buf;
    t->offset = 0;
    t->len = c->size;
    t->component = index;
    t->epoch++;
    t->allow_not_modified = false;
    ctx->fr.state = SUIT_FR_URL;
    esp_suit_ota_event_component_t ev = { .index = (uint8_t)index, .size = c->plain_size };
    strlcpy(ev.id, c->id, sizeof(ev.id));
    strlcpy(ev.uri, ctx->url_buf, sizeof(ev.uri));
    suit_post_event(ESP_SUIT_OTA_EVENT_COMPONENT_NEXT, &ev, sizeof(ev));
    ESP_LOGI(TAG, "fetching %s from %s (%lu bytes)", c->id, ctx->url_buf, (unsigned long)c->size);
    return ESP_OK;
}

static esp_err_t become_ready(struct esp_suit_ota_ctx *ctx)
{
    ctx->fr.state = SUIT_FR_READY;
    ctx->st = SUIT_ST_READY;
    if (ctx->t != NULL) {
        ctx->t->done = true;
        ctx->t->len = 0;
    }
    suit_post_event(ESP_SUIT_OTA_EVENT_READY, NULL, 0);
    ESP_LOGI(TAG, "every component staged and verified, call esp_suit_ota_commit()");
    return ESP_SUIT_OTA_READY;
}

/* the component of job j takes that job's resource: a staging component holds one after another */
static void job_load(struct esp_suit_ota_ctx *ctx, size_t j)
{
    const suit_job_t *job = &ctx->jobs[j];
    suit_component_t *c = &ctx->comp[job->fetch];
    c->size = job->size;
    c->plain_size = job->plain_size;
    memcpy(c->digest, job->digest, SUIT_DIGEST_LEN);
    strlcpy(c->uri, job->uri, sizeof(c->uri));
    c->integrated = job->integrated;
#if CONFIG_ESP_SUIT_OTA_ENCRYPTED_PAYLOAD
    c->encrypted = job->encrypted;
#endif
    c->state = SUIT_COMP_PENDING;
    ctx->cur_job = j;
}

/*
 * suit-directive-copy, run once the source's bytes are verified: they are read back and written
 * into the destination through the same path as a fetch, so a copy that decrypts checks the tag
 * and the plaintext digest, and an app image is verified, exactly like a fetched one.
 */
static esp_err_t run_copy(struct esp_suit_ota_ctx *ctx, const suit_job_t *job)
{
    suit_component_t *src = &ctx->comp[job->fetch];
    size_t dst = job->copy_to;
    const esp_partition_t *part = job->skip_fetch ? src->target.active : src->target.staging;
    ESP_LOGI(TAG, "%s: copying %lu bytes from %s%s", ctx->comp[dst].id, (unsigned long)job->plain_size, src->id,
#if CONFIG_ESP_SUIT_OTA_ENCRYPTED_PAYLOAD
             ctx->comp[dst].encrypted ? ", decrypting" : ""
#else
             ""
#endif
            );
    esp_err_t err = suit_stream_open(ctx, dst);
    if (err != ESP_OK) {
        return err;
    }
    uint8_t *buf = malloc(SUIT_COPY_CHUNK);
    if (buf == NULL) {
        return ESP_ERR_NO_MEM;
    }
    for (size_t off = 0; err == ESP_OK && off < job->plain_size; off += SUIT_COPY_CHUNK) {
        size_t n = job->plain_size - off < SUIT_COPY_CHUNK ? job->plain_size - off : SUIT_COPY_CHUNK;
        if (!job->skip_fetch && src->target.sink != NULL) {
            err = src->target.sink->read(src->target.sink->ctx, off, buf, n);
        } else if (part != NULL) {
            err = suit_sink_part_read(part, off, buf, n);
        } else {
            err = ESP_ERR_SUIT_OTA_UNSUPPORTED;
        }
        if (err == ESP_OK) {
            err = suit_payload_write(ctx, buf, n);
        }
    }
    free(buf);
    if (err == ESP_OK) {
        err = suit_stream_close(ctx, dst);
    }
    ctx->progress_mark = 0;
    return err;
}

/* the job whose bytes just arrived is done: its copy, if it has one, follows at once */
static esp_err_t job_done(struct esp_suit_ota_ctx *ctx)
{
    if (ctx->cur_job == SIZE_MAX) {
        return ESP_OK;
    }
    suit_job_t *job = &ctx->jobs[ctx->cur_job];
    ctx->cur_job = SIZE_MAX;
    job->done = true;
    return job->copy_to == SUIT_COMPONENT_NONE ? ESP_OK : run_copy(ctx, job);
}

esp_err_t suit_after_envelope(struct esp_suit_ota_ctx *ctx)
{
    if (!ctx->planned) {
        ESP_LOGE(TAG, "envelope ended before the install sequence was available");
        return ESP_ERR_SUIT_OTA_SEVERED;
    }
    for (size_t j = ctx->job_pos; j < ctx->num_jobs; j++) {
        const suit_job_t *job = &ctx->jobs[j];
        if (job->done || job->skip_fetch) {
            continue;
        }
        if (job->integrated) {
            ESP_LOGE(TAG, "integrated payload for %s is missing from the envelope", ctx->comp[job->fetch].id);
            return ESP_ERR_SUIT_OTA_INCOMPLETE;
        }
        if (ctx->t == NULL) {       /* nothing enclosed it and there is nowhere to fetch it from */
            ESP_LOGE(TAG, "%s needs a transport but the campaign is a stream", ctx->comp[job->fetch].id);
            return ESP_ERR_SUIT_OTA_NO_TRANSPORT;
        }
    }
    while (ctx->job_pos < ctx->num_jobs) {
        size_t j = ctx->job_pos++;
        suit_job_t *job = &ctx->jobs[j];
        if (job->done) {
            continue;
        }
        esp_err_t err;
        if (job->skip_fetch) {
            ctx->cur_job = j;
            err = job_done(ctx);           /* nothing to fetch: the copy reads the source as it is */
        } else if (job->size == 0) {
            /* an empty resource: nothing to fetch, but its digest is still checked */
            job_load(ctx, j);
            err = suit_stream_open(ctx, job->fetch);
            if (err == ESP_OK) {
                err = suit_payload_boundary(ctx);
            }
        } else {
            job_load(ctx, j);
            return redirect_to(ctx, job->fetch);
        }
        if (err != ESP_OK) {
            return err;
        }
    }
    return become_ready(ctx);
}

/* ---------- manifest completion ---------- */

esp_err_t suit_run_plan_if_ready(struct esp_suit_ota_ctx *ctx)
{
    if (ctx->planned || ctx->needed_sections != 0) {
        return ESP_OK;
    }
    esp_err_t err = suit_exec_plan(ctx);
    if (err != ESP_OK) {
        if (err == ESP_ERR_SUIT_OTA_CONDITION) {
            ESP_LOGE(TAG, "manifest is not for this device");
        }
        return err;
    }
    ctx->planned = true;
    size_t pending = 0;
    for (size_t i = 0; i < ctx->num_comp; i++) {
        if (ctx->comp[i].state == SUIT_COMP_PENDING) {
            pending++;
        }
    }
    esp_suit_ota_event_manifest_t ev = {
        .sequence_number = ctx->man.sequence_number,
        .num_components = (uint8_t)ctx->num_comp,
        .num_pending = (uint8_t)pending,
    };
    strlcpy(ev.description, ctx->description, sizeof(ev.description));
    suit_post_event(ESP_SUIT_OTA_EVENT_MANIFEST_VERIFIED, &ev, sizeof(ev));
    ESP_LOGI(TAG, "manifest verified: sequence %llu, %u components, %u to fetch",
             (unsigned long long)ctx->man.sequence_number, (unsigned)ctx->num_comp, (unsigned)pending);
    if (pending == 0 && ctx->man.sequence_number == ctx->floor) {
        ESP_LOGI(TAG, "same release, every component already installed");
        return ESP_ERR_SUIT_OTA_UP_TO_DATE;
    }
    return ESP_OK;
}

/* the update description in the configured language, from the inline or the severed text section */
static esp_err_t keep_description(struct esp_suit_ota_ctx *ctx, const uint8_t *text, size_t len)
{
    if (suit_text_description(text, len, CONFIG_ESP_SUIT_OTA_TEXT_LANG, ctx->description,
                              sizeof(ctx->description)) == ESP_ERR_SUIT_OTA_FORMAT) {
        ESP_LOGE(TAG, "the text section is not well formed");
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    return ESP_OK;
}

esp_err_t suit_on_manifest_complete(struct esp_suit_ota_ctx *ctx)
{
    uint8_t manifest_digest[SUIT_DIGEST_LEN];
    esp_err_t err = suit_cose_verify(ctx->auth.ptr, ctx->auth.len, ctx->manifest_bstr.ptr, ctx->manifest_bstr.len,
                                     ctx->cfg.keys, ctx->cfg.num_keys, manifest_digest);
    if (err != ESP_OK) {
        return err;
    }
    suit_cbor_head_t h;
    int hl = suit_cbor_head(ctx->manifest_bstr.ptr, ctx->manifest_bstr.len, &h);
    if (hl <= 0) {
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    err = suit_manifest_parse(ctx->manifest_bstr.ptr + hl, ctx->manifest_bstr.len - hl, &ctx->man);
    if (err != ESP_OK) {
        return err;
    }
    err = suit_persist_sequence_floor(&ctx->floor);     /* read once: the UP_TO_DATE check reuses it */
    if (err != ESP_OK) {
        return err;
    }
    if (ctx->man.sequence_number < ctx->floor) {
        ESP_LOGE(TAG, "sequence number %llu is below the installed %llu",
                 (unsigned long long)ctx->man.sequence_number, (unsigned long long)ctx->floor);
        return ESP_ERR_SUIT_OTA_SEQUENCE;
    }
    ctx->num_comp = ctx->man.num_components;
    for (size_t i = 0; i < ctx->num_comp; i++) {
        suit_component_t *c = &ctx->comp[i];
        memset(c, 0, sizeof(*c));
        c->index = (uint8_t)i;
        suit_cid_to_string(ctx->man.cid_parts[i], ctx->man.cid_num_parts[i], c->id, sizeof(c->id));
        err = suit_map_resolve(ctx, i);
        if (err != ESP_OK) {
            return err;
        }
    }
    err = suit_map_check_release(ctx);
    if (err != ESP_OK) {
        return err;
    }
    err = suit_exec_check_sequence_shape(ctx, &ctx->man.shared_seq, true);
    if (err == ESP_OK) {
        err = suit_exec_check_sequence_shape(ctx, &ctx->man.validate, false);
    }
    if (err == ESP_OK && ctx->man.install.present && !ctx->man.install.severed) {
        err = suit_exec_check_sequence_shape(ctx, &ctx->man.install.bytes, false);
    }
    if (err == ESP_OK && ctx->man.payload_fetch.present && !ctx->man.payload_fetch.severed) {
        err = suit_exec_check_sequence_shape(ctx, &ctx->man.payload_fetch.bytes, false);
    }
    if (err != ESP_OK) {
        return err;
    }
    if (ctx->man.text.present && !ctx->man.text.severed &&
            keep_description(ctx, ctx->man.text.bytes.ptr, ctx->man.text.bytes.len) != ESP_OK) {
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    ctx->needed_sections = 0;
    if (ctx->man.install.present && ctx->man.install.severed) {
        ctx->needed_sections |= 1u << SUIT_ENV_INSTALL;
    }
    if (ctx->man.payload_fetch.present && ctx->man.payload_fetch.severed) {
        ctx->needed_sections |= 1u << SUIT_ENV_PAYLOAD_FETCH;
    }
    ctx->manifest_verified = true;
    return suit_run_plan_if_ready(ctx);
}

esp_err_t suit_on_severed_section(struct esp_suit_ota_ctx *ctx, int key, const uint8_t *bstr_with_head,
                                  size_t len, const uint8_t digest[SUIT_DIGEST_LEN])
{
    suit_section_t *s = (key == SUIT_ENV_INSTALL) ? &ctx->man.install : &ctx->man.payload_fetch;
    if (memcmp(digest, s->digest, SUIT_DIGEST_LEN) != 0) {
        ESP_LOGE(TAG, "severed section %d has the wrong digest", key);
        return ESP_ERR_SUIT_OTA_SEVERED;
    }
    suit_cbor_head_t h;
    int hl = suit_cbor_head(bstr_with_head, len, &h);
    if (hl <= 0) {
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    s->bytes.ptr = bstr_with_head + hl;
    s->bytes.len = len - hl;
    esp_err_t err = suit_exec_check_sequence_shape(ctx, &s->bytes, false);
    if (err != ESP_OK) {
        return err;
    }
    ctx->needed_sections &= ~(1u << key);
    return suit_run_plan_if_ready(ctx);
}

esp_err_t suit_on_text_bytes(struct esp_suit_ota_ctx *ctx, const uint8_t *content, size_t len,
                             const uint8_t digest[SUIT_DIGEST_LEN])
{
    if (memcmp(digest, ctx->man.text.digest, SUIT_DIGEST_LEN) != 0) {
        ESP_LOGE(TAG, "severed text has the wrong digest");
        return ESP_ERR_SUIT_OTA_SEVERED;
    }
    return content != NULL ? keep_description(ctx, content, len) : ESP_OK;
}

/*
 * Draft section 7.5: the envelope key of an enclosed payload is the component's URI. A payload the
 * manifest author enclosed carries the fragment-only reference as written, "#f1". A payload an
 * intermediary pre-fetched carries the full URI it came from. Either way the key must equal the
 * URI byte for byte: "f1" is a different resource from "#f1".
 */
int suit_find_integrated_component(struct esp_suit_ota_ctx *ctx, const char *name, size_t name_len)
{
    for (size_t j = 0; j < ctx->num_jobs; j++) {
        const suit_job_t *job = &ctx->jobs[j];
        if (job->done || job->skip_fetch) {
            continue;
        }
        size_t ulen = strlen(job->uri);
        if (ulen == name_len && memcmp(job->uri, name, name_len) == 0) {
            job_load(ctx, j);
            return (int)job->fetch;
        }
    }
    return -1;
}

/* ---------- payload bytes ---------- */

esp_err_t suit_payload_write(struct esp_suit_ota_ctx *ctx, const uint8_t *data, size_t len)
{
    size_t idx = ctx->current;
    esp_err_t err = suit_stream_write(ctx, idx, data, len);
    if (err != ESP_OK) {
        return err;
    }
    suit_component_t *c = &ctx->comp[idx];
    if (c->bytes_written - ctx->progress_mark >= SUIT_PROGRESS_STEP_BYTES) {
        ctx->progress_mark = c->bytes_written;
        esp_suit_ota_event_progress_t ev = { .index = (uint8_t)idx, .bytes_written = c->bytes_written,
                                             .size = c->plain_size
                                           };
        suit_post_event(ESP_SUIT_OTA_EVENT_PROGRESS, &ev, sizeof(ev));
    }
    return ESP_OK;
}

esp_err_t suit_payload_boundary(struct esp_suit_ota_ctx *ctx)
{
    size_t idx = ctx->current;
    esp_err_t err = suit_stream_close(ctx, idx);
    if (err != ESP_OK) {
        return err;
    }
    ctx->progress_mark = 0;
    return job_done(ctx);
}

/* ---------- API ---------- */

void suit_ctx_free(struct esp_suit_ota_ctx *ctx)
{
    if (ctx == NULL) {
        return;
    }
    if (ctx->lock != NULL) {
        vSemaphoreDelete(ctx->lock);
    }
#if CONFIG_ESP_SUIT_OTA_ENCRYPTED_PAYLOAD
    for (size_t i = 0; i < SUIT_MAX_COMP; i++) {
        suit_decrypt_abort(&ctx->comp[i].decrypt);   /* a content key unwrapped but never used */
    }
#endif
    free(ctx->arena);
    free(ctx);
}

esp_err_t esp_suit_ota_begin(const esp_suit_ota_config_t *cfg, esp_suit_ota_transport_t *t,
                             esp_suit_ota_handle_t *out)
{
    bool have_vendor = (cfg != NULL) && ((cfg->vendor_ids != NULL && cfg->num_vendor_ids > 0) ||
                                         (cfg->vendor_pens != NULL && cfg->num_vendor_pens > 0));
    if (cfg == NULL || out == NULL || cfg->keys == NULL || cfg->num_keys == 0 ||
            !have_vendor || cfg->class_ids == NULL || cfg->num_class_ids == 0 ||
            (cfg->map == NULL && cfg->map_len > 0) ||
            (cfg->vendor_ids == NULL && cfg->num_vendor_ids > 0) ||
            (cfg->vendor_pens == NULL && cfg->num_vendor_pens > 0) ||
            (cfg->content_algs == NULL && cfg->num_content_algs > 0) ||
            (cfg->kex_algs == NULL && cfg->num_kex_algs > 0)) {
        return ESP_ERR_INVALID_ARG;         /* every list with a count needs its pointer */
    }
    if (t != NULL && t->url == NULL) {
        return ESP_ERR_INVALID_ARG;         /* where the envelope comes from */
    }
    *out = NULL;
    const esp_suit_ota_slots_ops_t *ops = cfg->slots_ops;

    suit_persist_use_slots_ops(ops);

    bool copy_failed = false, waiting = false;
    char stuck[SUIT_MAX_COMP][17];
    size_t num_stuck = 0;
    /* a release from before: finish or forget it */
    esp_err_t serr = suit_persist_settle_with(ops, &copy_failed, &waiting);
    if (waiting) {
        /* the slots of the last release wait for the application's confirm or revert */
        if (serr != ESP_OK) {
            ESP_LOGE(TAG, "the pending data copy failed again: %s", esp_err_to_name(serr));
        }
        ESP_LOGE(TAG, "the slots backend holds a release that is not settled: confirm or revert it first");
        return ESP_ERR_SUIT_OTA_STATE;
    }
    if (serr != ESP_OK && copy_failed) {
        /*
         * Its copies failed again. Any attempt so far may have erased or part written a live
         * partition, so every live partition of those copies that exists and does not hold its
         * image is one the next release must write (checked with the map, before a byte is
         * fetched; a damaged live image never matches, so it is fetched again). The release stays
         * pending until a release replaces it. Only when there is no such partition is it dropped.
         */
        esp_err_t derr = serr;
        serr = suit_persist_pending_dsts(stuck, &num_stuck);
        if (serr == ESP_OK && num_stuck == 0) {
            ESP_LOGW(TAG, "the pending release cannot be finished (%s), so it is dropped", esp_err_to_name(derr));
            serr = suit_persist_drop_pending();
        } else if (serr == ESP_OK) {
            ESP_LOGW(TAG, "the pending release cannot be finished (%s): the next release must update its data",
                     esp_err_to_name(derr));
        }
    }
    if (serr == ESP_ERR_SUIT_OTA_STATE) {
        /* a new campaign would write the slot and the staging partitions the pending release uses */
        ESP_LOGE(TAG, "a release is activated and waits for a restart: restart before the next update");
        return serr;
    }
    if (serr != ESP_OK) {
        /* the stored state cannot be read or written: fail closed, with the reason */
        ESP_LOGE(TAG, "the stored release state cannot be settled: %s", esp_err_to_name(serr));
        return serr;
    }
    esp_ota_img_states_t st;
    serr = esp_ota_get_state_partition(esp_ota_get_running_partition(), &st);
    if (serr == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGE(TAG, "the running app is not confirmed yet");
        return ESP_ERR_SUIT_OTA_STATE;
    }
    if (serr != ESP_OK && serr != ESP_ERR_NOT_FOUND && serr != ESP_ERR_NOT_SUPPORTED) {
        /* no rollback state (NOT_FOUND, NOT_SUPPORTED) means confirmed; a read error proves nothing */
        ESP_LOGE(TAG, "the state of the running app cannot be read: %s", esp_err_to_name(serr));
        return serr;
    }
    struct esp_suit_ota_ctx *ctx = calloc(1, sizeof(*ctx));
    if (ctx != NULL) {
        memcpy(ctx->stuck_dst, stuck, num_stuck * sizeof(stuck[0]));
        ctx->num_stuck = num_stuck;
    }
    if (ctx == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ctx->arena_size = CONFIG_ESP_SUIT_OTA_ENVELOPE_BUF;
    ctx->arena = malloc(ctx->arena_size);
    ctx->lock = xSemaphoreCreateRecursiveMutex();
    if (ctx->arena == NULL || ctx->lock == NULL) {
        suit_ctx_free(ctx);
        return ESP_ERR_NO_MEM;
    }
    ctx->cfg = *cfg;
    ctx->t = t;
    ctx->current = SIZE_MAX;
    ctx->cur_job = SIZE_MAX;
    ctx->st = SUIT_ST_FEEDING;
    if (t != NULL) {
        ctx->caller_url = t->url;
        if (strlcpy(ctx->base_url, t->url, sizeof(ctx->base_url)) >= sizeof(ctx->base_url)) {
            /* payload URIs resolve against it: a cut base would point them somewhere else */
            ESP_LOGE(TAG, "the manifest URL is longer than CONFIG_ESP_SUIT_OTA_URI_MAX - 1");
            suit_ctx_free(ctx);
            return ESP_ERR_INVALID_ARG;
        }
        t->mode = mode_of(t->url);
        if (getter_for(t, t->mode)->get == NULL) {
            ESP_LOGE(TAG, "no getter registered for %s", t->url);
            suit_ctx_free(ctx);
            return ESP_ERR_SUIT_OTA_NO_TRANSPORT;
        }
        t->offset = 0;
        t->len = ESP_SUIT_OTA_LEN_UNKNOWN;
        t->component = SIZE_MAX;
        t->epoch++;
        t->done = false;
        t->allow_not_modified = true;
        t->manifest_etag[0] = '\0';
        t->manifest_url[0] = '\0';
    }
    *out = ctx;
    return ESP_OK;
}

static void fail(struct esp_suit_ota_ctx *ctx, esp_err_t err)
{
    size_t failed = ctx->current;                          /* the component, before the abort forgets it */
    if (failed != SIZE_MAX) {
        suit_stream_abort(ctx, failed);
    }
    ctx->sticky_err = err;
    if (err == ESP_ERR_SUIT_OTA_UP_TO_DATE) {
        /* nothing to do is not a failure: no abort event, and the campaign simply ends */
        ctx->fr.state = SUIT_FR_FAILED;
        ESP_LOGI(TAG, "nothing to install: the release is already in place");
        return;
    }
    suit_post_abort(err, (uint8_t)ctx->fr.state, failed);  /* the phase where it failed, then FAILED */
    ctx->fr.state = SUIT_FR_FAILED;
    ESP_LOGE(TAG, "campaign failed: %s (0x%x)", esp_suit_ota_err_to_name(err) ? esp_suit_ota_err_to_name(err)
             : esp_err_to_name(err), err);
}

esp_err_t esp_suit_ota_feed(esp_suit_ota_handle_t h, const void *data, size_t len, size_t *used)
{
    if (h == NULL || used == NULL || (data == NULL && len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    *used = 0;
    LOCK(h);
    esp_err_t err;
    if (h->sticky_err != ESP_OK) {
        err = h->sticky_err;
    } else if (h->st == SUIT_ST_READY && len > 0) {
        /* the same bytes in the buffer that ended the campaign fail in the framer: so must these */
        ESP_LOGE(TAG, "bytes after the campaign became ready");
        err = ESP_ERR_SUIT_OTA_FORMAT;
        fail(h, err);
    } else if (h->st != SUIT_ST_FEEDING) {
        err = (h->st == SUIT_ST_READY) ? ESP_SUIT_OTA_READY : ESP_ERR_SUIT_OTA_STATE;
    } else {
        err = suit_frame_feed(h, data, len, used);
        if (err != ESP_OK && err != ESP_SUIT_OTA_READY) {
            fail(h, err);
        }
    }
    UNLOCK(h);
    return err;
}

esp_err_t esp_suit_ota_commit(esp_suit_ota_handle_t h)
{
    if (h == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    LOCK(h);
    esp_err_t err;
    if (h->sticky_err != ESP_OK) {
        err = h->sticky_err;
    } else if (h->st != SUIT_ST_READY) {
        err = ESP_ERR_SUIT_OTA_STATE;
    } else {
        err = suit_exec_validate(h);
        if (err == ESP_OK) {
            h->st = SUIT_ST_COMMITTED;
            ESP_LOGI(TAG, "validate sequence passed");
        } else {
            if (err == ESP_ERR_SUIT_OTA_CONDITION) {
                err = ESP_ERR_SUIT_OTA_DIGEST;
            }
            fail(h, err);
        }
    }
    UNLOCK(h);
    return err;
}

esp_err_t esp_suit_ota_end(esp_suit_ota_handle_t h)
{
    if (h == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    LOCK(h);
    if (h->current != SIZE_MAX) {
        suit_stream_abort(h, h->current);
    }
    suit_close_getters(h->t);
    if (h->t != NULL && h->t->url == h->url_buf) {
        h->t->url = h->caller_url;          /* never leave the caller a pointer into freed memory */
    }
    UNLOCK(h);
    suit_ctx_free(h);
    return ESP_OK;
}

esp_err_t esp_suit_ota_get_info(esp_suit_ota_handle_t h, esp_suit_ota_info_t *info)
{
    if (h == NULL || info == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    LOCK(h);
    if (!h->manifest_verified) {
        UNLOCK(h);
        return ESP_ERR_SUIT_OTA_STATE;
    }
    memset(info, 0, sizeof(*info));
    info->sequence_number = h->man.sequence_number;
    info->num_components = h->num_comp;
    for (size_t i = 0; i < h->num_comp; i++) {
        if (h->comp[i].state == SUIT_COMP_PENDING || h->comp[i].state == SUIT_COMP_WRITING) {
            info->num_pending++;
        }
    }
    strlcpy(info->description, h->description, sizeof(info->description));
    UNLOCK(h);
    return ESP_OK;
}

esp_err_t esp_suit_ota_get_component(esp_suit_ota_handle_t h, size_t index, esp_suit_ota_component_t *out)
{
    if (h == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    LOCK(h);
    if (!h->manifest_verified || index >= h->num_comp) {
        UNLOCK(h);
        return h->manifest_verified ? ESP_ERR_INVALID_ARG : ESP_ERR_SUIT_OTA_STATE;
    }
    suit_component_t *c = &h->comp[index];
    memset(out, 0, sizeof(*out));
    strlcpy(out->id, c->id, sizeof(out->id));
    strlcpy(out->uri, c->uri, sizeof(out->uri));
    out->integrated = c->integrated;
    out->size = c->size;
    memcpy(out->digest, c->digest, SUIT_DIGEST_LEN);
    out->verify = c->target.verify;
    out->bytes_written = c->bytes_written;
    switch (c->state) {
    case SUIT_COMP_INSTALLED: out->state = ESP_SUIT_COMP_ALREADY_INSTALLED; break;
    case SUIT_COMP_STAGED: out->state = ESP_SUIT_COMP_STAGED_VERIFIED; break;
    default: out->state = ESP_SUIT_COMP_NEEDED; break;
    }
    UNLOCK(h);
    return ESP_OK;
}

esp_err_t esp_suit_ota_get_installed_info(esp_suit_ota_info_t *info)
{
    if (info == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    suit_installed_t r;
    memset(info, 0, sizeof(*info));
    /*
     * A release waiting for its restart, or one whose data copy failed and is retried later, is not
     * installed yet: the installed record is the answer. Any other failure is returned as itself.
     */
    bool copy_failed = false, waiting = false;
    esp_err_t err = suit_persist_settle_with(suit_persist_slots_ops(), &copy_failed, &waiting);
    if (err == ESP_ERR_SUIT_OTA_SLOTS) {
        err = ESP_OK;                       /* the backend gives no verdict yet: the installed record is the answer */
    }
    if (err != ESP_OK && err != ESP_ERR_SUIT_OTA_STATE && !copy_failed) {
        info->sequence_number = CONFIG_ESP_SUIT_OTA_INITIAL_SEQ;
        return err;
    }
    err = suit_persist_installed_read(&r);
    if (err != ESP_OK) {
        info->sequence_number = CONFIG_ESP_SUIT_OTA_INITIAL_SEQ;
        return err;                         /* ESP_ERR_NOT_FOUND: nothing installed yet */
    }
    info->sequence_number = r.sequence_number;
    info->num_components = r.num;
    strlcpy(info->description, r.description, sizeof(info->description));
    return ESP_OK;
}
