#include "gnss_http.h"
#include "farid.h"
#include "cJSON.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

// Keep the protocol's native field names and raw accuracy values. In
// particular, the CASIC revisions disagree about the scaling of tAcc.
static cJSON *decode(casic_query_t query, const uint8_t *p, size_t size)
{
    const casic_config_t *cfg = casic_config(query);
    size_t expected;
    if (cfg)
        expected = cfg->length;
    else switch (query) {
    case CASIC_NAV_SOL: expected = 72; break;
    case CASIC_TIM_TP: expected = 24; break;
    case CASIC_NAV_CLOCK: expected = 64; break;
    case CASIC_NAV_TIMEUTC: expected = 24; break;
    case CASIC_NAV_DOP: expected = 28; break;
    default: return NULL;
    }
    if (size != expected)
        return NULL;
    cJSON *o = cJSON_CreateObject();
    if (!o)
        return NULL;
#define NUM(key, val) do { \
    double value = (val); \
    if (!(isfinite(value) ? cJSON_AddNumberToObject(o, key, value) \
                          : cJSON_AddNullToObject(o, key))) \
        goto failed; \
} while (0)
    if (cfg) {
        for (unsigned i = 0; i < cfg->count; i++)
            NUM(cfg->fields[i].name, casic_field_value(&cfg->fields[i], p));
        return o;
    }
    NUM("runTime", casic_u32(p));
    switch (query) {
    case CASIC_NAV_SOL:
        NUM("posValid", p[4]);
        NUM("numSV", p[8]);
        NUM("ecefX", casic_r8(p + 24));
        NUM("ecefY", casic_r8(p + 32));
        NUM("ecefZ", casic_r8(p + 40));
        NUM("pAcc", casic_r4(p + 48));
        break;
    case CASIC_TIM_TP:
        NUM("qErr", casic_r4(p + 4));
        NUM("tow", casic_r8(p + 8));
        NUM("wn", casic_u16(p + 16));
        NUM("refTime", p[18]);
        NUM("utcValid", p[19]);
        break;
    case CASIC_NAV_CLOCK:
        NUM("freqBias", casic_r4(p + 4));
        NUM("tAcc", casic_r4(p + 8));
        NUM("fAcc", casic_r4(p + 12));
        break;
    case CASIC_NAV_TIMEUTC:
        NUM("tAcc", casic_r4(p + 4));
        NUM("msErr", casic_r4(p + 8));
        NUM("ms", casic_u16(p + 12));
        NUM("year", casic_u16(p + 14));
        NUM("month", p[16]);
        NUM("day", p[17]);
        NUM("hour", p[18]);
        NUM("min", p[19]);
        NUM("sec", p[20]);
        NUM("valid", p[21]);
        NUM("timeSrc", p[22]);
        break;
    case CASIC_NAV_DOP:
        NUM("pDop", casic_r4(p + 4));
        NUM("hDop", casic_r4(p + 8));
        NUM("vDop", casic_r4(p + 12));
        NUM("nDop", casic_r4(p + 16));
        NUM("eDop", casic_r4(p + 20));
        NUM("tDop", casic_r4(p + 24));
        break;
    default: goto failed;
    }
#undef NUM
    return o;
failed:
    cJSON_Delete(o);
    return NULL;
}

static esp_err_t json_response(httpd_req_t *req, const char *status, cJSON *o)
{
    char *body = o ? cJSON_PrintUnformatted(o) : NULL;
    cJSON_Delete(o);
    if (!body)
        return httpd_resp_send_500(req);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static esp_err_t json_error(httpd_req_t *req, const char *status, const char *error)
{
    cJSON *o = cJSON_CreateObject();
    if (!o || !cJSON_AddStringToObject(o, "error", error)) {
        cJSON_Delete(o);
        return httpd_resp_send_500(req);
    }
    return json_response(req, status, o);
}

static esp_err_t receiver_error(httpd_req_t *req, const char *error)
{
    const char *status = strstr(error, "timeout") || strstr(error, "no report")
                             ? "504 Gateway Timeout"
                         : strstr(error, "rejected") || strstr(error, "invalid CASIC")
                             ? "502 Bad Gateway"
                             : "503 Service Unavailable";
    return json_error(req, status, error);
}

static esp_err_t get(httpd_req_t *req)
{
    const char *name = req->user_ctx;
    uint8_t data[CASIC_PAYLOAD_BYTES];
    size_t size = 0;
    const char *err = gnss_query(name, data, &size);
    if (err)
        return receiver_error(req, err);
    casic_query_t query = casic_query_by_name(name);
    const casic_config_t *cfg = casic_config(query);
    if (cfg && size != cfg->length)
        return json_error(req, "502 Bad Gateway", "unsupported CASIC configuration payload length");
    return json_response(req, "200 OK", decode(query, data, size));
}

// Shared PATCH-style JSON body for every writable config register.
static uint32_t parse_patch(const casic_config_t *cfg, const char *body, size_t length,
                            uint8_t patch[CASIC_PAYLOAD_BYTES])
{
    if (cfg->count > 32 || memchr(body, 0, length))
        return 0;
    cJSON *o = cJSON_ParseWithLengthOpts(body, length + 1, NULL, true);
    uint32_t mask = 0;
    if (cJSON_IsObject(o)) {
        const cJSON *v;
        cJSON_ArrayForEach(v, o) {
            unsigned i;
            for (i = 0; i < cfg->count; i++)
                if (!strcmp(v->string, cfg->fields[i].name))
                    break;
            if (i == cfg->count || (mask & (1U << i)) || !cJSON_IsNumber(v) ||
                !casic_config_field(cfg, i, v->valuedouble, patch)) {
                mask = 0;
                break;
            }
            mask |= 1U << i;
        }
    }
    cJSON_Delete(o);
    return mask;
}

static esp_err_t post(httpd_req_t *req)
{
    const char *name = req->user_ctx;
    casic_query_t query = casic_query_by_name(name);
    const casic_config_t *cfg = casic_config(query);
    if (!cfg)
        return httpd_resp_send_500(req);
    char body[512], type[64];
    // Require a JSON content type rather than accepting cross-origin HTML forms.
    // Close the connection on an unread/partial body.
    if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof type) != ESP_OK ||
        strncasecmp(type, "application/json", 16) ||
        (type[16] != 0 && type[16] != ';' && type[16] != ' ')) {
        json_error(req, "415 Unsupported Media Type", "Content-Type must be application/json");
        return ESP_FAIL;
    }
    if (req->content_len >= sizeof body) {
        json_error(req, "413 Payload Too Large",
                   "GNSS configuration JSON body too large");
        return ESP_FAIL;
    }
    size_t used = 0;
    while (used < req->content_len) {
        int n = httpd_req_recv(req, body + used, req->content_len - used);
        if (n <= 0) {
            json_error(req, n == HTTPD_SOCK_ERR_TIMEOUT ? "408 Request Timeout" : "400 Bad Request",
                       "incomplete GNSS configuration JSON body");
            return ESP_FAIL;
        }
        used += n;
    }
    body[used] = 0;
    uint8_t patch[CASIC_PAYLOAD_BYTES] = {0}, data[CASIC_PAYLOAD_BYTES];
    uint32_t mask = parse_patch(cfg, body, used, patch);
    if (!mask)
        return json_error(req, "400 Bad Request", "invalid GNSS configuration fields");

    // Read the live config even when every field was supplied. The receiver
    // owns the block; only the bytes corresponding to supplied keys change.
    size_t size = 0;
    const char *err = gnss_query(name, data, &size);
    if (err)
        return receiver_error(req, err);
    if (size != cfg->length)
        return json_error(req, "502 Bad Gateway", "unsupported CASIC configuration payload length");
    if (!casic_config_apply(cfg, data, size, patch, mask))
        return json_error(req, "400 Bad Request", "invalid GNSS configuration parameters");
    err = gnss_write_config(query, data, size);
    if (err)
        return receiver_error(req, err);
    const casic_field_t *ack = &cfg->fields[cfg->ack_field];
    cJSON *o = cJSON_CreateObject();
    if (!o || !cJSON_AddBoolToObject(o, "ack", true) ||
        !cJSON_AddNumberToObject(o, ack->name, casic_field_value(ack, data))) {
        cJSON_Delete(o);
        return httpd_resp_send_500(req);
    }
    return json_response(req, "200 OK", o);
}

void gnss_http_register(httpd_handle_t http)
{
    static const struct {
        const char *uri, *name;
    } routes[] = {
        {"/gnss/cfg-tmode", "cfg-tmode"}, {"/gnss/nav-sol", "nav-sol"},
        {"/gnss/tim-tp", "tim-tp"}, {"/gnss/nav-clock", "nav-clock"},
        {"/gnss/nav-timeutc", "nav-timeutc"}, {"/gnss/nav-dop", "nav-dop"},
        {"/gnss/cfg-tp", "cfg-tp"},
    };
    for (unsigned i = 0; i < sizeof routes / sizeof *routes; i++) {
        httpd_uri_t uri = {.uri = routes[i].uri, .method = HTTP_GET, .handler = get,
                           .user_ctx = (void *)routes[i].name};
        ESP_ERROR_CHECK(httpd_register_uri_handler(http, &uri));
    }
    // Every registered configuration with a writable schema gets the same
    // partial-update handler. No command-specific JSON write path is needed.
    for (unsigned i = 0; i < sizeof routes / sizeof *routes; i++)
        if (casic_config(casic_query_by_name(routes[i].name))) {
            httpd_uri_t uri = {.uri = routes[i].uri, .method = HTTP_POST, .handler = post,
                               .user_ctx = (void *)routes[i].name};
            ESP_ERROR_CHECK(httpd_register_uri_handler(http, &uri));
        }
}
