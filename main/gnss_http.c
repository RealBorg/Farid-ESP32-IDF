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
    size_t expected;
    switch (query) {
    case CASIC_CFG_TMODE: expected = CASIC_TMODE_BYTES; break;
    case CASIC_PPS: expected = CASIC_TP_BYTES; break;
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
    if (query != CASIC_CFG_TMODE && query != CASIC_PPS)
        NUM("runTime", casic_u32(p));
    switch (query) {
    case CASIC_CFG_TMODE:
        NUM("mode", casic_u32(p));
        NUM("fixedPosX", casic_r8(p + 4));
        NUM("fixedPosY", casic_r8(p + 12));
        NUM("fixedPosZ", casic_r8(p + 20));
        NUM("fixedPosVar", casic_r4(p + 28));
        NUM("svinMinDur", casic_u32(p + 32));
        NUM("svinVarLimit", casic_r4(p + 36));
        break;
    case CASIC_PPS:
        NUM("interval", casic_u32(p));
        NUM("width", casic_u32(p + 4));
        NUM("enable", p[8]);
        NUM("polar", p[9]);
        NUM("timeRef", p[10]);
        NUM("timeSource", p[11]);
        NUM("userDelay", casic_r4(p + 12));
        break;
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
    if (!strcmp(name, "cfg-tmode") && size != CASIC_TMODE_BYTES)
        return json_error(req, "502 Bad Gateway", "unsupported CFG-TMODE payload length");
    if (!strcmp(name, "cfg-tp") && size != CASIC_TP_BYTES)
        return json_error(req, "502 Bad Gateway", "unsupported CFG-TP payload length");
    return json_response(req, "200 OK", decode(casic_query_by_name(name), data, size));
}

static bool number(const cJSON *o, const char *key, double *out)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble))
        return false;
    *out = v->valuedouble;
    return true;
}

// A mask of present keys, or zero for duplicate/unknown fields.
static unsigned object_fields(const cJSON *o, const char *const *keys, unsigned count)
{
    unsigned fields = 0;
    const cJSON *v;
    cJSON_ArrayForEach(v, o) {
        unsigned i;
        for (i = 0; i < count; i++)
            if (!strcmp(v->string, keys[i]))
                break;
        if (i == count || (fields & (1U << i)))
            return 0;
        fields |= 1U << i;
    }
    return fields;
}

static bool parse_mode(const char *body, size_t length, casic_tmode_t *out)
{
    // Reject embedded NULs, trailing data, duplicate and unexpected fields.
    if (memchr(body, 0, length))
        return false;
    cJSON *o = cJSON_ParseWithLengthOpts(body, length + 1, NULL, true);
    double mode, duration;
    bool ok = cJSON_IsObject(o) && number(o, "mode", &mode) &&
              mode >= 0 && mode <= 2 && floor(mode) == mode;
    if (!ok)
        goto done;
    *out = (casic_tmode_t){.mode = (uint32_t)mode};
    const char *const keys[] = {"mode", "svinMinDur", "svinVarLimit",
                               "fixedPosX", "fixedPosY", "fixedPosZ", "fixedPosVar"};
    unsigned fields = object_fields(o, keys, sizeof keys / sizeof *keys);
    switch (out->mode) {
    case 0:
        ok = fields == 1;
        break;
    case 1:
        ok = fields == 7 && number(o, "svinMinDur", &duration) &&
             duration >= 1 && duration <= UINT32_MAX && floor(duration) == duration &&
             number(o, "svinVarLimit", &out->limit);
        if (ok)
            out->duration = (uint32_t)duration;
        break;
    case 2:
        ok = fields == 121 && number(o, "fixedPosX", &out->x) &&
             number(o, "fixedPosY", &out->y) && number(o, "fixedPosZ", &out->z) &&
             number(o, "fixedPosVar", &out->var);
        break;
    }
    // Reuse the wire encoder's validation, including float representability.
    uint8_t frame[CASIC_REQUEST_BYTES];
    ok = ok && casic_tmode_request(out, frame) != 0;
done:
    cJSON_Delete(o);
    return ok;
}

static bool parse_tp(const char *body, size_t length, casic_tp_t *out)
{
    if (memchr(body, 0, length))
        return false;
    cJSON *o = cJSON_ParseWithLengthOpts(body, length + 1, NULL, true);
    const char *const keys[] = {"interval", "width", "enable", "polar",
                               "timeRef", "timeSource", "userDelay"};
    const double maxima[] = {UINT32_MAX, UINT32_MAX, 3, 1, 1, UINT8_MAX};
    double v[7];
    bool ok = cJSON_IsObject(o) && object_fields(o, keys, 7) == 127;
    for (unsigned i = 0; ok && i < 7; i++) {
        ok = number(o, keys[i], &v[i]);
        if (ok && i < 6)
            ok = v[i] >= 0 && v[i] <= maxima[i] && floor(v[i]) == v[i];
    }
    if (ok) {
        *out = (casic_tp_t){.interval = (uint32_t)v[0], .width = (uint32_t)v[1],
                            .enable = (uint8_t)v[2], .polar = (uint8_t)v[3],
                            .time_ref = (uint8_t)v[4], .time_source = (uint8_t)v[5],
                            .user_delay = v[6]};
        uint8_t frame[CASIC_REQUEST_BYTES];
        ok = casic_tp_request(out, frame) != 0;
    }
    cJSON_Delete(o);
    return ok;
}

static esp_err_t post(httpd_req_t *req)
{
    bool tp = req->user_ctx && !strcmp(req->user_ctx, "cfg-tp");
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
                   tp ? "CFG-TP JSON body too large" : "CFG-TMODE JSON body too large");
        return ESP_FAIL;
    }
    size_t used = 0;
    while (used < req->content_len) {
        int n = httpd_req_recv(req, body + used, req->content_len - used);
        if (n <= 0) {
            json_error(req, n == HTTPD_SOCK_ERR_TIMEOUT ? "408 Request Timeout" : "400 Bad Request",
                       tp ? "incomplete CFG-TP JSON body" : "incomplete CFG-TMODE JSON body");
            return ESP_FAIL;
        }
        used += n;
    }
    body[used] = 0;
    const char *err;
    const char *key;
    unsigned selected;
    if (tp) {
        casic_tp_t config;
        if (!parse_tp(body, used, &config))
            return json_error(req, "400 Bad Request", "invalid CFG-TP JSON or pulse parameters");
        err = gnss_set_tp(&config);
        key = "enable";
        selected = config.enable;
    } else {
        casic_tmode_t mode;
        if (!parse_mode(body, used, &mode))
            return json_error(req, "400 Bad Request", "invalid CFG-TMODE JSON or mode parameters");
        err = gnss_set_tmode(&mode);
        key = "mode";
        selected = mode.mode;
    }
    if (err)
        return receiver_error(req, err);
    cJSON *o = cJSON_CreateObject();
    if (!o || !cJSON_AddBoolToObject(o, "ack", true) || !cJSON_AddNumberToObject(o, key, selected)) {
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
    httpd_uri_t uri = {.uri = "/gnss/cfg-tmode", .method = HTTP_POST, .handler = post};
    ESP_ERROR_CHECK(httpd_register_uri_handler(http, &uri));
    uri = (httpd_uri_t){.uri = "/gnss/cfg-tp", .method = HTTP_POST, .handler = post,
                        .user_ctx = "cfg-tp"};
    ESP_ERROR_CHECK(httpd_register_uri_handler(http, &uri));
}
