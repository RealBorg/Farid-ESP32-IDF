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

static const char *error, *write_error;
static unsigned reads, writes;
static casic_query_t last_query = CASIC_COUNT;
static uint8_t sample[CASIC_PAYLOAD_BYTES];
static size_t sample_size;
static uint8_t tmode_current[CASIC_TMODE_BYTES], tp_current[CASIC_TP_BYTES];
static size_t tmode_size = CASIC_TMODE_BYTES, tp_size = CASIC_TP_BYTES;

const char *gnss_query(const char *name, uint8_t out[CASIC_PAYLOAD_BYTES], size_t *size)
{
    last_query = casic_query_by_name(name);
    assert(last_query != CASIC_COUNT);
    reads++;
    if (error)
        return error;
    const uint8_t *p = sample;
    *size = sample_size;
    if (last_query == CASIC_CFG_TMODE) {
        p = tmode_current;
        *size = tmode_size;
    } else if (last_query == CASIC_PPS) {
        p = tp_current;
        *size = tp_size;
    }
    memcpy(out, p, *size);
    return NULL;
}
const char *gnss_write_config(casic_query_t query, const uint8_t *payload, size_t size)
{
    // Each write follows a read of the same live config block.
    assert(last_query == query);
    last_query = CASIC_COUNT;
    writes++;
    if (write_error)
        return write_error;
    if (query == CASIC_CFG_TMODE) {
        assert(size == sizeof tmode_current);
        memcpy(tmode_current, payload, size);
    } else {
        assert(query == CASIC_PPS && size == sizeof tp_current);
        memcpy(tp_current, payload, size);
    }
    return NULL;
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
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    assert(cJSON_IsNumber(v));
    return v->valuedouble;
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
            assert(value(o, "enable") == tp_current[8]);
        else
            assert(value(o, "mode") == casic_u32(tmode_current));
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
    const casic_config_t *tm = casic_config(CASIC_CFG_TMODE);
    const double values[] = {2, 1234567.25, -2345678.5, 3456789.75, 4, 600, 9};
    uint8_t patch[CASIC_PAYLOAD_BYTES] = {0};
    for (unsigned i = 0; i < tm->count; i++)
        assert(casic_config_field(tm, i, values[i], patch));
    assert(casic_config_apply(tm, tmode_current, 40, patch, 127));
    cJSON *o = read_route(0);
    for (unsigned i = 0; i < tm->count; i++)
        assert(value(o, tm->fields[i].name) == values[i]);
    cJSON_Delete(o);
    memset(sample, 0, sizeof sample);
    sample_size = 72;
    sample[4] = 7; sample[8] = 9;
    r8(24, values[1]); r8(32, values[2]); r8(40, values[3]); r4(48, 0.125);
    o = read_route(1);
    assert(value(o, "posValid") == 7 && value(o, "numSV") == 9 &&
           value(o, "ecefX") == values[1] && value(o, "ecefY") == values[2] &&
           value(o, "ecefZ") == values[3] && value(o, "pAcc") == 0.125);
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

    // A mode-only update preserves every other byte, including both fixed
    // coordinates and survey-in settings, regardless of the active mode.
    uint8_t old_tm[CASIC_TMODE_BYTES];
    memcpy(old_tm, tmode_current, sizeof old_tm);
    unsigned nread = reads, nwrite = writes;
    submit("{\"mode\":0}", "200 OK");
    assert(reads == nread + 1 && writes == nwrite + 1 &&
           casic_u32(tmode_current) == 0 && !memcmp(tmode_current + 4, old_tm + 4, 36));
    submit("{\"svinMinDur\":300}", "200 OK");
    assert(casic_u32(tmode_current) == 0 && casic_u32(tmode_current + 32) == 300 &&
           !memcmp(tmode_current + 4, old_tm + 4, 28) &&
           !memcmp(tmode_current + 36, old_tm + 36, 4));
    submit("{\"mode\":1}", "200 OK");
    assert(casic_u32(tmode_current) == 1 && casic_r4(tmode_current + 36) == 9);
    submit("{\"fixedPosY\":-555.25}", "200 OK");
    assert(casic_r8(tmode_current + 12) == -555.25 && casic_r8(tmode_current + 4) == values[1]);
    submit("{\"mode\":2,\"fixedPosVar\":0}", "200 OK");
    assert(casic_u32(tmode_current) == 2 && casic_r4(tmode_current + 28) == 0 &&
           casic_u32(tmode_current + 32) == 300);
    // Full JSON remains an accepted update, not a special replacement path.
    o = read_route(0);
    char *roundtrip = cJSON_PrintUnformatted(o);
    assert(roundtrip);
    nread = reads;
    submit(roundtrip, "200 OK");
    assert(reads == nread + 1);
    cJSON_free(roundtrip);
    cJSON_Delete(o);

    const uint8_t tp_payload[] = {0x40, 0x42, 0x0f, 0, 0xa0, 0x86, 1, 0, 3, 0, 1, 5, 0, 0, 0, 0};
    memcpy(tp_current, tp_payload, sizeof tp_payload);
    o = read_route(6);
    assert(value(o, "interval") == 1000000 && value(o, "width") == 100000 &&
           value(o, "enable") == 3 && value(o, "polar") == 0 &&
           value(o, "timeRef") == 1 && value(o, "timeSource") == 5 &&
           value(o, "userDelay") == 0 && !cJSON_GetObjectItem(o, "runTime"));
    cJSON_Delete(o);

    // Exactly the user's command: echo adds a newline and only enable is supplied.
    nread = reads;
    nwrite = writes;
    submit_route(8, "{ \"enable\": 2 }\n", "200 OK");
    assert(reads == nread + 1 && writes == nwrite + 1 &&
           tp_current[8] == 2 && !memcmp(tp_current, tp_payload, 8) &&
           !memcmp(tp_current + 9, tp_payload + 9, 7));
    // Preserve a non-default signed delay and unknown existing flags verbatim.
    submit_route(8, "{\"userDelay\":-1.25e-7,\"timeRef\":0}", "200 OK");
    assert(casic_r4(tp_current + 12) == (float)-1.25e-7 && tp_current[10] == 0);
    tp_current[11] = 3; // Reserved in the spec, but existing bytes are not our decision.
    uint8_t old_tp[CASIC_TP_BYTES];
    memcpy(old_tp, tp_current, sizeof old_tp);
    submit_route(8, "{\"enable\":3}", "200 OK");
    assert(tp_current[8] == 3 && !memcmp(tp_current, old_tp, 8) &&
           !memcmp(tp_current + 9, old_tp + 9, 7));
    submit_route(8, "{\"interval\":2000000,\"width\":200000}", "200 OK");
    assert(casic_u32(tp_current) == 2000000 && casic_u32(tp_current + 4) == 200000);
    o = read_route(6);
    assert(fabs(value(o, "userDelay") + 1.25e-7) < 1e-14);
    cJSON_Delete(o);

    const char *invalid_tm[] = {"{}", "{\"mode\":3}", "{\"mode\":1.5}",
        "{\"mode\":0,\"mode\":0}", "{\"svinMinDur\":4294967296}",
        "{\"svinVarLimit\":-1}", "{\"fixedPosVar\":1e100}",
        "{\"mode\":0} junk", "{\"mode\":0,\"other\":1}"};
    const char *invalid_tp[] = {"{}", "{\"enable\":4}", "{\"enable\":2.5}",
        "{\"enable\":2,\"enable\":3}", "{\"width\":0}", "{\"interval\":4294967296}",
        "{\"polar\":2}", "{\"timeRef\":2}", "{\"timeSource\":3}", "{\"timeSource\":256}",
        "{\"userDelay\":1e100}", "{\"enable\":true}", "{\"enable\":2,\"extra\":0}",
        "{\"enable\":2} trailing"};
    nread = reads; nwrite = writes;
    for (unsigned i = 0; i < sizeof invalid_tm / sizeof *invalid_tm; i++)
        submit(invalid_tm[i], "400 Bad Request");
    for (unsigned i = 0; i < sizeof invalid_tp / sizeof *invalid_tp; i++)
        submit_route(8, invalid_tp[i], "400 Bad Request");
    assert(reads == nread && writes == nwrite);
    // Width/period consistency needs the live configuration, but must not write.
    submit_route(8, "{\"width\":2000000}", "400 Bad Request");
    assert(reads == nread + 1 && writes == nwrite);
    assert(casic_u32(tp_current + 4) == 200000);

    // Failed reads, unsupported layout and failed ACKs cannot report success.
    error = "GNSS busy";
    submit_route(8, "{\"enable\":2}", "503 Service Unavailable");
    assert(writes == nwrite);
    error = "CASIC timeout";
    submit("{\"mode\":0}", "504 Gateway Timeout");
    assert(writes == nwrite);
    error = NULL;
    tmode_size = 28;
    submit("{\"mode\":0}", "502 Bad Gateway");
    assert(writes == nwrite);
    httpd_req_t get_fail = {.user_ctx = routes[0].user_ctx};
    assert(routes[0].handler(&get_fail) == ESP_OK && !strcmp(get_fail.status, "502 Bad Gateway"));
    tmode_size = 40;
    tp_size = 12;
    submit_route(8, "{\"enable\":2}", "502 Bad Gateway");
    assert(writes == nwrite);
    get_fail = (httpd_req_t){.user_ctx = routes[6].user_ctx};
    assert(routes[6].handler(&get_fail) == ESP_OK && !strcmp(get_fail.status, "502 Bad Gateway"));
    tp_size = 16;
    write_error = "receiver rejected CFG-TP write";
    submit_route(8, "{\"enable\":2}", "502 Bad Gateway");
    assert(tp_current[8] == 3);
    write_error = "CFG-TMODE ACK timeout";
    submit("{\"mode\":0}", "504 Gateway Timeout");
    assert(writes == nwrite + 2 && casic_u32(tmode_current) == 2);
    write_error = NULL;

    httpd_req_t bad = {.input = "{}", .content_len = 2, .content_type = "text/plain",
                      .user_ctx = routes[7].user_ctx};
    assert(routes[7].handler(&bad) == ESP_FAIL && !strcmp(bad.status, "415 Unsupported Media Type"));
    bad = (httpd_req_t){.input = "{}", .content_len = 512, .content_type = "application/json",
                       .user_ctx = routes[7].user_ctx};
    assert(routes[7].handler(&bad) == ESP_FAIL && !strcmp(bad.status, "413 Payload Too Large"));
    bad = (httpd_req_t){.input = "{}", .content_len = 4, .content_type = "application/json",
                       .user_ctx = routes[7].user_ctx};
    assert(routes[7].handler(&bad) == ESP_FAIL && !strcmp(bad.status, "408 Request Timeout"));
    assert(writes == nwrite + 2);
    puts("FARID GNSS HTTP tests passed");
}
