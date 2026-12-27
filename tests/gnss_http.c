// Exercise the production HTTP handlers with scripted receiver replies.
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int unused; } esp_netif_ip_info_t, esp_netif_dns_info_t;
typedef int esp_err_t;
typedef void *httpd_handle_t;
typedef struct {
    void *user_ctx;
    size_t content_len, offset;
    const char *input, *content_type, *status;
    char response[1024];
    bool json, no_store;
} httpd_req_t;
typedef struct {
    const char *uri;
    int method;
    esp_err_t (*handler)(httpd_req_t *);
    void *user_ctx;
} httpd_uri_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define HTTPD_SOCK_ERR_TIMEOUT -2
#define HTTP_GET 0
#define HTTP_POST 1
#define ESP_ERROR_CHECK(x) assert((x) == ESP_OK)
static httpd_uri_t routes[9];
static unsigned route_count;
static esp_err_t httpd_register_uri_handler(httpd_handle_t server, const httpd_uri_t *uri)
{
    (void)server;
    assert(route_count < sizeof routes / sizeof *routes);
    routes[route_count++] = *uri;
    return ESP_OK;
}
static esp_err_t httpd_resp_send_500(httpd_req_t *req) { req->status = "500"; return ESP_OK; }
static esp_err_t httpd_resp_set_status(httpd_req_t *req, const char *status)
{
    req->status = status;
    return ESP_OK;
}
static esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type)
{
    req->json = !strcmp(type, "application/json");
    return ESP_OK;
}
static esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *name, const char *value)
{
    req->no_store = !strcmp(name, "Cache-Control") && !strcmp(value, "no-store");
    return ESP_OK;
}
static esp_err_t httpd_resp_sendstr(httpd_req_t *req, const char *body)
{
    assert(strlen(body) < sizeof req->response);
    strcpy(req->response, body);
    return ESP_OK;
}
static esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *req, const char *name, char *out, size_t size)
{
    assert(!strcmp(name, "Content-Type"));
    if (!req->content_type || strlen(req->content_type) >= size)
        return ESP_FAIL;
    strcpy(out, req->content_type);
    return ESP_OK;
}
static int httpd_req_recv(httpd_req_t *req, char *out, size_t size)
{
    size_t remaining = strlen(req->input) - req->offset;
    if (!remaining)
        return HTTPD_SOCK_ERR_TIMEOUT;
    if (size > remaining)
        size = remaining;
    if (size > 3)
        size = 3; // fragmented HTTP body
    memcpy(out, req->input + req->offset, size);
    req->offset += size;
    return (int)size;
}
#include "../main/gnss_http.c"

static const char *error;
static unsigned writes;
static casic_tmode_t last_mode;
static casic_tp_t last_tp;
static unsigned tp_writes;
static uint8_t sample[CASIC_PAYLOAD_BYTES];
static size_t sample_size;
const char *gnss_query(const char *name, uint8_t out[CASIC_PAYLOAD_BYTES], size_t *size)
{
    assert(casic_query_by_name(name) != CASIC_COUNT);
    if (error)
        return error;
    memcpy(out, sample, sample_size);
    *size = sample_size;
    return NULL;
}
const char *gnss_set_tmode(const casic_tmode_t *mode)
{
    writes++;
    last_mode = *mode;
    return error;
}

const char *gnss_set_tp(const casic_tp_t *tp)
{
    tp_writes++;
    last_tp = *tp;
    return error;
}

static cJSON *read_route(unsigned i)
{
    httpd_req_t req = {.user_ctx = routes[i].user_ctx};
    assert(routes[i].method == HTTP_GET && routes[i].handler(&req) == ESP_OK);
    assert(req.json && req.no_store && !strcmp(req.status, "200 OK"));
    cJSON *o = cJSON_Parse(req.response);
    assert(cJSON_IsObject(o));
    return o;
}
static double value(cJSON *o, const char *key)
{
    double n;
    assert(number(o, key, &n));
    return n;
}
static void r4(unsigned offset, float f)
{
    uint32_t bits;
    memcpy(&bits, &f, 4);
    for (unsigned i = 0; i < 4; i++)
        sample[offset + i] = bits >> (8 * i);
}
static void r8(unsigned offset, double d)
{
    uint64_t bits;
    memcpy(&bits, &d, 8);
    for (unsigned i = 0; i < 8; i++)
        sample[offset + i] = bits >> (8 * i);
}
static void submit_route(unsigned route, const char *input, const char *status)
{
    httpd_req_t req = {.input = input, .content_len = strlen(input),
                      .content_type = "application/json", .user_ctx = routes[route].user_ctx};
    assert(routes[route].method == HTTP_POST);
    assert(routes[route].handler(&req) == ESP_OK);
    assert(req.json && req.no_store && !strcmp(req.status, status));
    if (!strcmp(status, "200 OK")) {
        cJSON *o = cJSON_Parse(req.response);
        assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "ack")));
        if (route == 8)
            assert(value(o, "enable") == last_tp.enable);
        cJSON_Delete(o);
    }
}
static void submit(const char *input, const char *status)
{
    submit_route(7, input, status);
}
int main(void)
{
    gnss_http_register(NULL);
    assert(route_count == 9 && !strcmp(routes[7].uri, "/gnss/cfg-tmode") &&
           !strcmp(routes[6].uri, "/gnss/cfg-tp") && !strcmp(routes[8].uri, "/gnss/cfg-tp"));
    uint8_t frame[CASIC_REQUEST_BYTES];
    casic_tmode_t mode = {.mode = 2, .x = 1234567.25, .y = -2345678.5, .z = 3456789.75, .var = 4};
    assert(casic_tmode_request(&mode, frame) == 50);
    sample_size = 40;
    memcpy(sample, frame + 6, sample_size);
    cJSON *o = read_route(0);
    assert(value(o, "mode") == 2 && value(o, "fixedPosX") == mode.x &&
           value(o, "fixedPosY") == mode.y && value(o, "fixedPosZ") == mode.z &&
           value(o, "fixedPosVar") == 4 && value(o, "svinMinDur") == 300 &&
           value(o, "svinVarLimit") == 0);
    cJSON_Delete(o);
    memset(sample, 0, sizeof sample);
    sample_size = 72;
    sample[4] = 7; sample[8] = 9;
    r8(24, mode.x); r8(32, mode.y); r8(40, mode.z); r4(48, 0.125);
    o = read_route(1);
    assert(value(o, "posValid") == 7 && value(o, "numSV") == 9 &&
           value(o, "ecefX") == mode.x && value(o, "ecefY") == mode.y &&
           value(o, "ecefZ") == mode.z && value(o, "pAcc") == 0.125);
    cJSON_Delete(o);
    memset(sample, 0, sizeof sample);
    sample_size = 24;
    r4(4, -2e-8f); r8(8, 345678.125); sample[16] = 0x92; sample[17] = 9;
    sample[18] = 16; sample[19] = 3;
    o = read_route(2);
    assert(fabs(value(o, "qErr") + 2e-8) < 1e-14 && value(o, "tow") == 345678.125 &&
           value(o, "wn") == 2450 && value(o, "refTime") == 16 && value(o, "utcValid") == 3);
    cJSON_Delete(o);
    sample_size = 64;
    r4(4, -93.25); r4(8, 36); r4(12, 4);
    o = read_route(3);
    assert(value(o, "freqBias") == -93.25 && value(o, "tAcc") == 36 && value(o, "fAcc") == 4);
    cJSON_Delete(o);
    sample_size = 24;
    r4(4, 25); sample[21] = 7;
    o = read_route(4);
    assert(value(o, "tAcc") == 25 && value(o, "valid") == 7);
    cJSON_Delete(o);
    sample_size = 28;
    r4(24, 0.75); r4(4, NAN);
    o = read_route(5);
    assert(value(o, "tDop") == 0.75 && cJSON_IsNull(cJSON_GetObjectItem(o, "pDop")));
    cJSON_Delete(o);

    submit("{\"mode\":1,\"svinMinDur\":300,\"svinVarLimit\":1.0}", "200 OK");
    assert(writes == 1 && last_mode.mode == 1 && last_mode.duration == 300 && last_mode.limit == 1);
    submit("{\"mode\":2,\"fixedPosX\":1234567.25,\"fixedPosY\":-2345678.5,"
           "\"fixedPosZ\":3456789.75,\"fixedPosVar\":4}", "200 OK");
    assert(writes == 2 && last_mode.mode == 2 && last_mode.y == mode.y && last_mode.var == 4);
    submit("{\"mode\":0}", "200 OK");
    assert(writes == 3 && last_mode.mode == 0);
    const char *invalid[] = {"{}", "{\"mode\":3}", "{\"mode\":1.5}", "{\"mode\":0,\"mode\":0}",
        "{\"mode\":1,\"svinMinDur\":0,\"svinVarLimit\":1}",
        "{\"mode\":1,\"svinMinDur\":300,\"svinVarLimit\":-1}",
        "{\"mode\":1,\"svinMinDur\":300,\"svinVarLimit\":1e100}",
        "{\"mode\":1,\"svinMinDur\":4294967296,\"svinVarLimit\":1}",
        "{\"mode\":2,\"fixedPosX\":1,\"fixedPosY\":2,\"fixedPosZ\":3}",
        "{\"mode\":0} junk", "{\"mode\":0,\"other\":1}"};
    for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; i++)
        submit(invalid[i], "400 Bad Request");
    assert(writes == 3);
    error = "receiver rejected CFG-TMODE write";
    submit("{\"mode\":0}", "502 Bad Gateway");
    error = "CFG-TMODE ACK timeout";
    submit("{\"mode\":0}", "504 Gateway Timeout");
    error = "GNSS busy";
    submit("{\"mode\":0}", "503 Service Unavailable");
    assert(writes == 6);
    httpd_req_t bad = {.input = "{}", .content_len = 2, .content_type = "text/plain"};
    assert(routes[7].handler(&bad) == ESP_FAIL && !strcmp(bad.status, "415 Unsupported Media Type"));
    bad = (httpd_req_t){.input = "{}", .content_len = 512, .content_type = "application/json"};
    assert(routes[7].handler(&bad) == ESP_FAIL && !strcmp(bad.status, "413 Payload Too Large"));
    bad = (httpd_req_t){.input = "{}", .content_len = 4, .content_type = "application/json"};
    assert(routes[7].handler(&bad) == ESP_FAIL && !strcmp(bad.status, "408 Request Timeout"));
    assert(writes == 6);
    httpd_req_t get_fail = {.user_ctx = routes[0].user_ctx};
    error = NULL;
    sample_size = 28;
    assert(routes[0].handler(&get_fail) == ESP_OK && !strcmp(get_fail.status, "502 Bad Gateway"));
    error = "no GNSS on this board";
    assert(routes[1].handler(&get_fail) == ESP_OK && !strcmp(get_fail.status, "503 Service Unavailable"));
    error = NULL;
    const uint8_t tp_payload[] = {0x40, 0x42, 0x0f, 0, 0xa0, 0x86, 1, 0, 3, 0, 1, 5, 0, 0, 0, 0};
    sample_size = sizeof tp_payload;
    memcpy(sample, tp_payload, sample_size);
    o = read_route(6);
    assert(value(o, "interval") == 1000000 && value(o, "width") == 100000 &&
           value(o, "enable") == 3 && value(o, "polar") == 0 &&
           value(o, "timeRef") == 1 && value(o, "timeSource") == 5 &&
           value(o, "userDelay") == 0 && !cJSON_GetObjectItem(o, "runTime"));
    // The full response is accepted as a POST without translating keys.
    char *roundtrip = cJSON_PrintUnformatted(o);
    assert(roundtrip);
    submit_route(8, roundtrip, "200 OK");
    assert(tp_writes == 1 && last_tp.enable == 3);
    cJSON_free(roundtrip);
    cJSON_Delete(o);
    r4(12, -1.25e-7f);
    o = read_route(6);
    assert(fabs(value(o, "userDelay") + 1.25e-7) < 1e-14);
    cJSON_Delete(o);
#define TP_REST "\"polar\":0,\"timeRef\":1,\"timeSource\":5,\"userDelay\":-1.25e-7}"
    const char *valid_tp = "{\"interval\":1000000,\"width\":100000,\"enable\":2," TP_REST;
    submit_route(8, valid_tp, "200 OK");
    assert(tp_writes == 2 && last_tp.interval == 1000000 && last_tp.width == 100000 &&
           last_tp.enable == 2 && last_tp.polar == 0 && last_tp.time_ref == 1 &&
           last_tp.time_source == 5 && last_tp.user_delay == -1.25e-7);
    const char *bad_tp[] = {
        "{}", "{\"enable\":2}",
        "{\"interval\":1000000,\"width\":0,\"enable\":2," TP_REST,
        "{\"interval\":100000,\"width\":100000,\"enable\":2," TP_REST,
        "{\"interval\":4294967296,\"width\":100000,\"enable\":2," TP_REST,
        "{\"interval\":1000000,\"width\":100000,\"enable\":4," TP_REST,
        "{\"interval\":1000000,\"width\":100000,\"enable\":2.5," TP_REST,
        "{\"interval\":1000000,\"width\":100000,\"enable\":2,\"enable\":3," TP_REST,
        "{\"interval\":1000000,\"width\":100000,\"enable\":2,\"polar\":2,\"timeRef\":1,\"timeSource\":5,\"userDelay\":0}",
        "{\"interval\":1000000,\"width\":100000,\"enable\":2,\"polar\":0,\"timeRef\":2,\"timeSource\":5,\"userDelay\":0}",
        "{\"interval\":1000000,\"width\":100000,\"enable\":2,\"polar\":0,\"timeRef\":1,\"timeSource\":3,\"userDelay\":0}",
        "{\"interval\":1000000,\"width\":100000,\"enable\":2,\"polar\":0,\"timeRef\":1,\"timeSource\":256,\"userDelay\":0}",
        "{\"interval\":1000000,\"width\":100000,\"enable\":2,\"polar\":0,\"timeRef\":1,\"timeSource\":5,\"userDelay\":1e100}",
        "{\"interval\":1000000,\"width\":100000,\"enable\":true," TP_REST,
        "{\"interval\":1000000,\"width\":100000,\"enable\":2,\"extra\":0," TP_REST,
        "{\"interval\":1000000,\"width\":100000,\"enable\":2," TP_REST " trailing"
    };
#undef TP_REST
    for (unsigned i = 0; i < sizeof bad_tp / sizeof *bad_tp; i++)
        submit_route(8, bad_tp[i], "400 Bad Request");
    assert(tp_writes == 2 && writes == 6);
    error = "receiver rejected CFG-TP write";
    submit_route(8, valid_tp, "502 Bad Gateway");
    error = "CFG-TP ACK timeout";
    submit_route(8, valid_tp, "504 Gateway Timeout");
    error = "GNSS busy";
    submit_route(8, valid_tp, "503 Service Unavailable");
    assert(tp_writes == 5);
    error = NULL;
    sample_size = 12;
    get_fail = (httpd_req_t){.user_ctx = routes[6].user_ctx};
    assert(routes[6].handler(&get_fail) == ESP_OK && !strcmp(get_fail.status, "502 Bad Gateway"));
    puts("FARID GNSS HTTP tests passed");
}
