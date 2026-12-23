/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "suit_cbor.h"
#include "esp_suit_ota_err.h"

int suit_cbor_head(const uint8_t *p, size_t n, suit_cbor_head_t *h)
{
    if (n < 1) {
        return 0;
    }
    uint8_t ib = p[0];
    h->major = ib >> SUIT_CBOR_MAJOR_SHIFT;
    h->ai = ib & SUIT_CBOR_AI_MASK;
    if (h->ai <= SUIT_CBOR_AI_DIRECT_MAX) {
        h->val = h->ai;
        h->len = 1;
        return 1;
    }
    size_t need;
    switch (h->ai) {
    case SUIT_CBOR_AI_1BYTE: need = sizeof(uint8_t); break;
    case SUIT_CBOR_AI_2BYTE: need = sizeof(uint16_t); break;
    case SUIT_CBOR_AI_4BYTE: need = sizeof(uint32_t); break;
    case SUIT_CBOR_AI_8BYTE: need = sizeof(uint64_t); break;
    default: return -1;             /* 28..30 reserved, 31 indefinite */
    }
    if (n < 1 + need) {
        return 0;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < need; i++) {
        v = (v << 8) | p[1 + i];
    }
    if (h->major == SUIT_CBOR_SIMPLE) {
        if (h->ai != SUIT_CBOR_AI_1BYTE || v < SUIT_CBOR_SIMPLE_1BYTE_MIN) {
            return -1;              /* floats are not part of the profile; simple values 0..31 use ai directly */
        }
    } else {
        /* shortest form: the value must not fit a smaller argument */
        uint64_t floor = (need == sizeof(uint8_t)) ? SUIT_CBOR_1BYTE_MIN : (need == sizeof(uint16_t)) ? SUIT_CBOR_2BYTE_MIN :
                         (need == sizeof(uint32_t)) ? SUIT_CBOR_4BYTE_MIN : SUIT_CBOR_8BYTE_MIN;
        if (v < floor) {
            return -1;
        }
    }
    h->val = v;
    h->len = (uint8_t)(1 + need);
    return h->len;
}

esp_err_t suit_cbor_peek(const suit_cbor_t *c, suit_cbor_head_t *h)
{
    int r = suit_cbor_head(c->p, (size_t)(c->end - c->p), h);
    return r > 0 ? ESP_OK : ESP_ERR_SUIT_OTA_FORMAT;
}

static esp_err_t take_head(suit_cbor_t *c, uint8_t major, suit_cbor_head_t *h)
{
    esp_err_t err = suit_cbor_peek(c, h);
    if (err != ESP_OK) {
        return err;
    }
    if (h->major != major) {
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    c->p += h->len;
    return ESP_OK;
}

esp_err_t suit_cbor_get_uint(suit_cbor_t *c, uint64_t *v)
{
    suit_cbor_head_t h;
    esp_err_t err = take_head(c, SUIT_CBOR_UINT, &h);
    if (err == ESP_OK) {
        *v = h.val;
    }
    return err;
}

esp_err_t suit_cbor_get_int(suit_cbor_t *c, int64_t *v)
{
    suit_cbor_head_t h;
    esp_err_t err = suit_cbor_peek(c, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (h.major == SUIT_CBOR_UINT) {
        if (h.val > INT64_MAX) {
            return ESP_ERR_SUIT_OTA_FORMAT;
        }
        *v = (int64_t)h.val;
    } else if (h.major == SUIT_CBOR_NINT) {
        if (h.val > INT64_MAX) {
            return ESP_ERR_SUIT_OTA_FORMAT;
        }
        *v = -1 - (int64_t)h.val;
    } else {
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    c->p += h.len;
    return ESP_OK;
}

static esp_err_t get_string(suit_cbor_t *c, uint8_t major, const uint8_t **ptr, size_t *len)
{
    suit_cbor_head_t h;
    esp_err_t err = take_head(c, major, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (h.val > (uint64_t)(c->end - c->p)) {
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    *ptr = c->p;
    *len = (size_t)h.val;
    c->p += h.val;
    return ESP_OK;
}

esp_err_t suit_cbor_get_bstr(suit_cbor_t *c, const uint8_t **ptr, size_t *len)
{
    return get_string(c, SUIT_CBOR_BSTR, ptr, len);
}

esp_err_t suit_cbor_get_tstr(suit_cbor_t *c, const uint8_t **ptr, size_t *len)
{
    return get_string(c, SUIT_CBOR_TSTR, ptr, len);
}

esp_err_t suit_cbor_get_bool(suit_cbor_t *c, bool *v)
{
    suit_cbor_head_t h;
    esp_err_t err = suit_cbor_peek(c, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (h.major != SUIT_CBOR_SIMPLE || h.len != 1 || (h.val != SUIT_CBOR_SIMPLE_FALSE && h.val != SUIT_CBOR_SIMPLE_TRUE)) {
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    *v = (h.val == SUIT_CBOR_SIMPLE_TRUE);
    c->p += 1;
    return ESP_OK;
}

esp_err_t suit_cbor_get_nil(suit_cbor_t *c)
{
    suit_cbor_head_t h;
    esp_err_t err = suit_cbor_peek(c, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (h.major != SUIT_CBOR_SIMPLE || h.len != 1 || h.val != SUIT_CBOR_SIMPLE_NULL) {
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    c->p += 1;
    return ESP_OK;
}

esp_err_t suit_cbor_get_array(suit_cbor_t *c, size_t *count)
{
    suit_cbor_head_t h;
    esp_err_t err = take_head(c, SUIT_CBOR_ARRAY, &h);
    if (err == ESP_OK) {
        if (h.val > (uint64_t)(c->end - c->p)) {
            return ESP_ERR_SUIT_OTA_FORMAT;   /* every item takes at least one byte */
        }
        *count = (size_t)h.val;
    }
    return err;
}

esp_err_t suit_cbor_get_map(suit_cbor_t *c, size_t *count)
{
    suit_cbor_head_t h;
    esp_err_t err = take_head(c, SUIT_CBOR_MAP, &h);
    if (err == ESP_OK) {
        if (h.val > (uint64_t)(c->end - c->p) / SUIT_CBOR_ITEMS_PER_MAP_ENTRY) {
            return ESP_ERR_SUIT_OTA_FORMAT;
        }
        *count = (size_t)h.val;
    }
    return err;
}

esp_err_t suit_cbor_get_tag(suit_cbor_t *c, uint64_t *tag)
{
    suit_cbor_head_t h;
    esp_err_t err = take_head(c, SUIT_CBOR_TAG, &h);
    if (err == ESP_OK) {
        *tag = h.val;
    }
    return err;
}

esp_err_t suit_cbor_skip(suit_cbor_t *c)
{
    uint64_t pending = 1;
    while (pending > 0) {
        suit_cbor_head_t h;
        esp_err_t err = suit_cbor_peek(c, &h);
        if (err != ESP_OK) {
            return err;
        }
        c->p += h.len;
        pending--;
        /*
         * Every item still to come takes at least one byte, so a count is checked against the bytes
         * left before it is added: a declared count near 2^64 can then never wrap the counter.
         */
        uint64_t rem = (uint64_t)(c->end - c->p);
        switch (h.major) {
        case SUIT_CBOR_BSTR:
        case SUIT_CBOR_TSTR:
            if (h.val > rem) {
                return ESP_ERR_SUIT_OTA_FORMAT;
            }
            c->p += h.val;
            break;
        case SUIT_CBOR_ARRAY:
            if (h.val > rem) {
                return ESP_ERR_SUIT_OTA_FORMAT;
            }
            pending += h.val;
            break;
        case SUIT_CBOR_MAP:
            if (h.val > rem / SUIT_CBOR_ITEMS_PER_MAP_ENTRY) {
                return ESP_ERR_SUIT_OTA_FORMAT;
            }
            pending += SUIT_CBOR_ITEMS_PER_MAP_ENTRY * h.val;
            break;
        case SUIT_CBOR_TAG:
            pending += 1;
            break;
        default:
            break;
        }
        if (pending > (uint64_t)(c->end - c->p)) {
            return ESP_ERR_SUIT_OTA_FORMAT;
        }
    }
    return ESP_OK;
}

esp_err_t suit_cbor_get_raw(suit_cbor_t *c, const uint8_t **ptr, size_t *len)
{
    const uint8_t *start = c->p;
    esp_err_t err = suit_cbor_skip(c);
    if (err != ESP_OK) {
        return err;
    }
    *ptr = start;
    *len = (size_t)(c->p - start);
    return ESP_OK;
}

esp_err_t suit_cbor_map_keys_unique(const suit_cbor_t *at)
{
    suit_cbor_t c = *at;
    size_t n = 0;
    if (suit_cbor_get_map(&c, &n) != ESP_OK || n > SUIT_CBOR_UNIQUE_KEYS_MAX) {
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    const uint8_t *key[SUIT_CBOR_UNIQUE_KEYS_MAX];
    size_t key_len[SUIT_CBOR_UNIQUE_KEYS_MAX];
    for (size_t i = 0; i < n; i++) {
        if (suit_cbor_get_raw(&c, &key[i], &key_len[i]) != ESP_OK || suit_cbor_skip(&c) != ESP_OK) {
            return ESP_ERR_SUIT_OTA_FORMAT;
        }
        for (size_t j = 0; j < i; j++) {
            if (key_len[j] == key_len[i] && memcmp(key[j], key[i], key_len[i]) == 0) {
                return ESP_ERR_SUIT_OTA_FORMAT;     /* RFC 8949 section 5.6: a map key appears once */
            }
        }
    }
    return ESP_OK;
}

esp_err_t suit_cbor_maps_disjoint(const uint8_t *prot, size_t prot_len, const uint8_t *unprot, size_t unprot_len)
{
    if (prot_len == 0) {
        return ESP_OK;                              /* a zero-length protected header has no labels */
    }
    suit_cbor_t a, b;
    suit_cbor_init(&a, prot, prot_len);
    size_t na = 0, nb = 0;
    if (suit_cbor_get_map(&a, &na) != ESP_OK || na > SUIT_CBOR_UNIQUE_KEYS_MAX) {
        return ESP_ERR_SUIT_OTA_FORMAT;
    }
    for (size_t i = 0; i < na; i++) {
        const uint8_t *ka;
        size_t ka_len;
        if (suit_cbor_get_raw(&a, &ka, &ka_len) != ESP_OK || suit_cbor_skip(&a) != ESP_OK) {
            return ESP_ERR_SUIT_OTA_FORMAT;
        }
        suit_cbor_init(&b, unprot, unprot_len);
        if (suit_cbor_get_map(&b, &nb) != ESP_OK || nb > SUIT_CBOR_UNIQUE_KEYS_MAX) {
            return ESP_ERR_SUIT_OTA_FORMAT;
        }
        for (size_t j = 0; j < nb; j++) {
            const uint8_t *kb;
            size_t kb_len;
            if (suit_cbor_get_raw(&b, &kb, &kb_len) != ESP_OK || suit_cbor_skip(&b) != ESP_OK) {
                return ESP_ERR_SUIT_OTA_FORMAT;
            }
            if (ka_len == kb_len && memcmp(ka, kb, ka_len) == 0) {
                return ESP_ERR_SUIT_OTA_FORMAT;     /* RFC 9052 section 3: a label in one bucket only */
            }
        }
    }
    return ESP_OK;
}

size_t suit_cbor_put_head(uint8_t out[SUIT_CBOR_HEAD_MAX], uint8_t major, uint64_t v)
{
    size_t arg;                         /* bytes of the argument after the initial byte, shortest form */
    if (v <= SUIT_CBOR_AI_DIRECT_MAX) {
        out[0] = SUIT_CBOR_INITIAL(major, v);
        return 1;
    } else if (v < SUIT_CBOR_2BYTE_MIN) {
        out[0] = SUIT_CBOR_INITIAL(major, SUIT_CBOR_AI_1BYTE);
        arg = 1;
    } else if (v < SUIT_CBOR_4BYTE_MIN) {
        out[0] = SUIT_CBOR_INITIAL(major, SUIT_CBOR_AI_2BYTE);
        arg = 2;
    } else {
        out[0] = SUIT_CBOR_INITIAL(major, SUIT_CBOR_AI_4BYTE);
        arg = 4;
    }
    for (size_t i = 0; i < arg; i++) {  /* big-endian */
        out[1 + i] = (uint8_t)(v >> (8 * (arg - 1 - i)));
    }
    return 1 + arg;
}
