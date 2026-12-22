/* Minimal JSON parser for touch2key layout configs.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#ifndef T2K_JSON_H
#define T2K_JSON_H

#include <stdbool.h>
#include <stddef.h>

enum json_type {
    JSON_NULL,
    JSON_BOOL,
    JSON_NUMBER,
    JSON_STRING,
    JSON_ARRAY,
    JSON_OBJECT
};

struct json_value;

struct json_pair {
    char *key;
    struct json_value *value;
    size_t value_start, value_end; /* byte offsets into the parsed document */
};

struct json_value {
    enum json_type type;
    union {
        bool boolean;
        double number;
        char *string;
        struct {
            struct json_value **items;
            size_t count;
            size_t cap;
        } array;
        struct {
            struct json_pair *pairs;
            size_t count;
            size_t cap;
        } object;
    } u;
};

struct json_value *json_parse(const char *text, char *err, size_t errlen);
void json_free(struct json_value *v);

const struct json_value *json_object_get(const struct json_value *obj, const char *key);
const char *json_get_string(const struct json_value *obj, const char *key);
bool json_get_number(const struct json_value *obj, const char *key, double *out);
bool json_get_bool(const struct json_value *obj, const char *key, bool *out);
bool json_get_int(const struct json_value *obj, const char *key, int *out);

#endif
