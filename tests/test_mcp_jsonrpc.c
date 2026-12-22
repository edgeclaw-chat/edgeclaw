/* test_mcp_jsonrpc: the pure protocol layer for MCP. No network, no server -- every case
 * feeds a frame or a JSON value straight in and checks the exact output. */

#include "edc_mcp_jsonrpc.h"
#include "edc_utf8.h"
#include "sds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define TEST(name) printf("\n-- %s\n", name)
#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "    FAIL: "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); g_fail++; } \
    else { printf("    ok: "); printf(__VA_ARGS__); printf("\n"); g_pass++; } \
} while (0)

static void test_request_and_notify()
{
    TEST("request / notification frames are well-formed JSON-RPC 2.0");
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "name", "search");
    sds req = edc_mcp_jsonrpc_request(7, "tools/call", params);
    cJSON *root = cJSON_Parse(req);
    CHECK(root != NULL, "request parses: %s", req);
    cJSON *ver = cJSON_GetObjectItem(root, "jsonrpc");
    cJSON *id = cJSON_GetObjectItem(root, "id");
    cJSON *method = cJSON_GetObjectItem(root, "method");
    CHECK(cJSON_IsString(ver) && strcmp(ver->valuestring, "2.0") == 0, "jsonrpc=2.0");
    CHECK(cJSON_IsNumber(id) && id->valuedouble == 7, "id=7");
    CHECK(cJSON_IsString(method) && strcmp(method->valuestring, "tools/call") == 0, "method correct");
    CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(root, "params"), "name") != NULL, "params carried");
    cJSON_Delete(root);
    cJSON_Delete(params);
    sdsfree(req);

    sds note = edc_mcp_jsonrpc_notify("notifications/initialized", NULL);
    root = cJSON_Parse(note);
    CHECK(root && !cJSON_GetObjectItem(root, "id"), "notification has no id: %s", note);
    CHECK(cJSON_GetObjectItem(root, "method") != NULL, "notification has method");
    cJSON_Delete(root);
    sdsfree(note);
}

static void test_lifecycle_helpers()
{
    TEST("lifecycle constructors emit the expected methods and fields");
    sds init = edc_mcp_jsonrpc_initialize(1, "2025-06-18");
    cJSON *root = cJSON_Parse(init);
    cJSON *params = root ? cJSON_GetObjectItem(root, "params") : NULL;
    CHECK(params && cJSON_IsObject(cJSON_GetObjectItem(params, "capabilities")),
          "initialize capabilities is an object: %s", init);
    cJSON *ci = params ? cJSON_GetObjectItem(params, "clientInfo") : NULL;
    CHECK(ci && cJSON_GetObjectItem(ci, "name") != NULL, "clientInfo.name present");
    cJSON *pv = params ? cJSON_GetObjectItem(params, "protocolVersion") : NULL;
    CHECK(pv && strcmp(pv->valuestring, "2025-06-18") == 0, "protocolVersion correct");
    cJSON_Delete(root);
    sdsfree(init);

    sds tl = edc_mcp_jsonrpc_tools_list(2, "page2");
    root = cJSON_Parse(tl);
    params = root ? cJSON_GetObjectItem(root, "params") : NULL;
    CHECK(params && cJSON_GetObjectItem(params, "cursor") != NULL, "tools/list carries cursor");
    cJSON_Delete(root);
    sdsfree(tl);

    tl = edc_mcp_jsonrpc_tools_list(3, NULL);
    root = cJSON_Parse(tl);
    CHECK(root && !cJSON_GetObjectItem(root, "params"), "tools/list without cursor has no params");
    cJSON_Delete(root);
    sdsfree(tl);

    cJSON *args = cJSON_CreateObject();
    cJSON_AddNumberToObject(args, "limit", 5);
    sds call = edc_mcp_jsonrpc_tools_call(4, "search", args);
    root = cJSON_Parse(call);
    params = root ? cJSON_GetObjectItem(root, "params") : NULL;
    CHECK(params && cJSON_GetObjectItem(params, "arguments") != NULL, "tools/call carries arguments");
    cJSON_Delete(root);
    cJSON_Delete(args);
    sdsfree(call);

    sds canc = edc_mcp_jsonrpc_cancelled(9);
    root = cJSON_Parse(canc);
    CHECK(root && !cJSON_GetObjectItem(root, "id") &&
          cJSON_GetObjectItem(root, "method") != NULL, "cancelled is a notification: %s", canc);
    cJSON_Delete(root);
    sdsfree(canc);

    /* NULL/empty inputs are handled without crashing (the defensive branches in the
     * constructors). These are API-contract tests, not a production path. */
    sds def = edc_mcp_jsonrpc_initialize(1, NULL);
    root = cJSON_Parse(def);
    params = root ? cJSON_GetObjectItem(root, "params") : NULL;
    CHECK(params && cJSON_GetObjectItem(params, "protocolVersion") != NULL, "initialize with NULL version uses default");
    cJSON_Delete(root); sdsfree(def);

    def = edc_mcp_jsonrpc_request(5, NULL, NULL);
    root = cJSON_Parse(def);
    CHECK(root && cJSON_GetObjectItem(root, "method") != NULL, "request with NULL method is safe");
    cJSON_Delete(root); sdsfree(def);

    def = edc_mcp_jsonrpc_notify(NULL, NULL);
    root = cJSON_Parse(def);
    CHECK(root && cJSON_GetObjectItem(root, "method") != NULL, "notify with NULL method is safe");
    cJSON_Delete(root); sdsfree(def);

    def = edc_mcp_jsonrpc_tools_call(6, NULL, NULL);
    root = cJSON_Parse(def);
    params = root ? cJSON_GetObjectItem(root, "params") : NULL;
    CHECK(params && cJSON_GetObjectItem(params, "name") != NULL, "tools_call with NULL name is safe");
    cJSON_Delete(root); sdsfree(def);

    def = edc_mcp_jsonrpc_tools_list(7, "");
    root = cJSON_Parse(def);
    CHECK(root && !cJSON_GetObjectItem(root, "params"), "empty cursor emits no params");
    cJSON_Delete(root); sdsfree(def);
}

static void test_parse_classify()
{
    TEST("parse, classify and id extraction");
    const char *good = "{\"jsonrpc\":\"2.0\",\"id\":12,\"result\":{\"x\":1}}";
    cJSON *root = edc_mcp_jsonrpc_parse(good, strlen(good));
    CHECK(root != NULL, "valid response parses");
    CHECK(edc_mcp_jsonrpc_is_response(root), "classified as response");
    CHECK(!edc_mcp_jsonrpc_is_notification(root), "not a notification");
    int64_t id = -1;
    CHECK(edc_mcp_jsonrpc_response_id(root, &id) && id == 12, "id extracted = %lld", (long long)id);
    CHECK(edc_mcp_jsonrpc_result(root) != NULL && edc_mcp_jsonrpc_error(root) == NULL, "result, no error");
    cJSON_Delete(root);

    const char *bad = "{\"jsonrpc\":\"1.0\",\"id\":1,\"result\":{}}";
    CHECK(edc_mcp_jsonrpc_parse(bad, strlen(bad)) == NULL, "non-2.0 frame refused");
    const char *junk = "not json";
    CHECK(edc_mcp_jsonrpc_parse(junk, strlen(junk)) == NULL, "garbage refused");

    const char *err = "{\"jsonrpc\":\"2.0\",\"id\":3,\"error\":{\"code\":-32601,\"message\":\"no method\"}}";
    root = edc_mcp_jsonrpc_parse(err, strlen(err));
    cJSON *e = edc_mcp_jsonrpc_error(root);
    int code = 0;
    const char *msg = edc_mcp_jsonrpc_error_message(e, &code);
    CHECK(msg && strcmp(msg, "no method") == 0 && code == -32601, "error code/message extracted");
    CHECK(edc_mcp_jsonrpc_result(root) == NULL, "no result on error");
    cJSON_Delete(root);
}

static void test_content_to_text()
{
    TEST("CallToolResult content blocks become text with markers");
    cJSON *result = cJSON_Parse("{\"content\":["
        "{\"type\":\"text\",\"text\":\"line1\"},"
        "{\"type\":\"text\",\"text\":\"line2\"},"
        "{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"xxx\"},"
        "{\"type\":\"resource\",\"uri\":\"file:///x\",\"text\":\"ignored\"}"
        "],\"isError\":true}");
    bool is_error = false;
    sds text = edc_mcp_jsonrpc_content_to_text(result, &is_error);
    CHECK(is_error, "isError flag surfaced");
    CHECK(strcmp(text, "line1\nline2\n[image omitted: image/png]\n[resource file:///x]") == 0,
          "text joined with markers: '%s'", text);
    sdsfree(text);
    cJSON_Delete(result);

    /* A block without a type defaults to text; a non-array content and a NULL result are safe. */
    result = cJSON_Parse("{\"content\":[{\"text\":\"untyped\"},{\"type\":\"image\"}]}");
    text = edc_mcp_jsonrpc_content_to_text(result, NULL);
    CHECK(text && strstr(text, "untyped") != NULL && strstr(text, "[image omitted: unknown]") != NULL,
          "untyped block defaults to text, image without mimeType marked: '%s'", text ? text : "(null)");
    sdsfree(text);
    cJSON_Delete(result);
    result = cJSON_Parse("{\"content\":{}}");
    text = edc_mcp_jsonrpc_content_to_text(result, NULL);
    CHECK(text && sdslen(text) == 0, "non-array content => empty text");
    sdsfree(text);
    cJSON_Delete(result);
    text = edc_mcp_jsonrpc_content_to_text(NULL, NULL);
    CHECK(text && sdslen(text) == 0, "NULL result => empty text");
    sdsfree(text);
}

static void test_tools_and_cursor()
{
    TEST("tools/list result: tools array and nextCursor");
    cJSON *result = cJSON_Parse("{\"tools\":[{\"name\":\"a\"},{\"name\":\"b\"}],\"nextCursor\":\"p2\"}");
    cJSON *tools = edc_mcp_jsonrpc_tools_from_list(result);
    CHECK(tools && cJSON_GetArraySize(tools) == 2, "two tools extracted");
    const char *cur = edc_mcp_jsonrpc_next_cursor(result);
    CHECK(cur && strcmp(cur, "p2") == 0, "cursor extracted");
    cJSON_Delete(result);

    result = cJSON_Parse("{\"tools\":[]}");
    CHECK(edc_mcp_jsonrpc_tools_from_list(result) != NULL, "empty tools array is still an array");
    CHECK(edc_mcp_jsonrpc_next_cursor(result) == NULL, "no cursor => NULL");
    cJSON_Delete(result);

    /* Empty cursor string and wrong-typed fields are treated as absent. */
    result = cJSON_Parse("{\"tools\":{},\"nextCursor\":\"\"}");
    CHECK(edc_mcp_jsonrpc_next_cursor(result) == NULL, "empty cursor => NULL");
    CHECK(edc_mcp_jsonrpc_tools_from_list(result) == NULL, "tools must be an array");
    cJSON_Delete(result);
    CHECK(edc_mcp_jsonrpc_tools_from_list(NULL) == NULL, "NULL result => NULL tools");
    CHECK(edc_mcp_jsonrpc_next_cursor(NULL) == NULL, "NULL result => NULL cursor");
}

static void test_sanitize_and_signature()
{
    TEST("description sanitising and parameter signature");
    sds clean = edc_mcp_jsonrpc_sanitize_description("  hello\nworld\t!  ", 0);
    CHECK(strcmp(clean, "hello world !") == 0, "control chars collapsed: '%s'", clean);
    sdsfree(clean);

    clean = edc_mcp_jsonrpc_sanitize_description(NULL, 0);
    CHECK(clean && sdslen(clean) == 0, "NULL description => empty");
    sdsfree(clean);
    clean = edc_mcp_jsonrpc_sanitize_description("\n\n\t", 0);
    CHECK(clean && sdslen(clean) == 0, "only control chars => empty");
    sdsfree(clean);
    /* max_len caps the output; the 1000 default applies when max_len == 0. */
    char long_desc[1200];
    memset(long_desc, 'x', sizeof(long_desc) - 1);
    long_desc[sizeof(long_desc) - 1] = '\0';
    clean = edc_mcp_jsonrpc_sanitize_description(long_desc, 50);
    CHECK(clean && sdslen(clean) == 50, "max_len respected: %zu", clean ? sdslen(clean) : 0);
    sdsfree(clean);
    clean = edc_mcp_jsonrpc_sanitize_description(long_desc, 0);
    CHECK(clean && sdslen(clean) == 1000, "default cap 1000: %zu", clean ? sdslen(clean) : 0);
    sdsfree(clean);
    /* The byte cap must never split a multi-byte UTF-8 character: the old byte-wise
     * loop produced trailing half-sequences (e3 80, e4 b8, e6) and made providers
     * reject the whole request with HTTP 400. */
    char *cjk = NULL;
    size_t cjk_len = 399; /* 133 complete 3-byte characters, no partial tail */
    cjk = malloc(cjk_len + 1);
    for (size_t i = 0; i < cjk_len; i += 3)
    {
        cjk[i] = 0xe4; cjk[i + 1] = 0xb8; cjk[i + 2] = 0xad; /* 中 */
    }
    cjk[cjk_len] = '\0';
    for (size_t cap = 1; cap <= 20; cap++)
    {
        clean = edc_mcp_jsonrpc_sanitize_description(cjk, cap);
        CHECK(clean && edc_utf8_is_valid(clean, sdslen(clean)) && sdslen(clean) <= cap,
              "cap=%zu keeps UTF-8 valid (len=%zu)", cap, clean ? sdslen(clean) : 0);
        sdsfree(clean);
    }
    free(cjk);
    clean = edc_mcp_jsonrpc_sanitize_description("abc\xe3\x80" "def", 0);
    CHECK(clean && edc_utf8_is_valid(clean, sdslen(clean)), "invalid UTF-8 input is repaired: %s", clean);
    sdsfree(clean);
    /* Whitespace/invalid bytes near the cap and exact-size caps exercise the
     * budget boundary without breaking UTF-8 characters. */
    clean = edc_mcp_jsonrpc_sanitize_description("  a  b", 2);
    CHECK(clean && sdslen(clean) <= 2, "whitespace near cap stays in budget");
    sdsfree(clean);
    clean = edc_mcp_jsonrpc_sanitize_description("\xff\xff", 2);
    CHECK(clean && edc_utf8_is_valid(clean, sdslen(clean)), "invalid byte near cap stays valid UTF-8");
    sdsfree(clean);
    clean = edc_mcp_jsonrpc_sanitize_description("中a", 3);
    CHECK(clean && strcmp(clean, "中") == 0, "cap=3 keeps one CJK character only");
    sdsfree(clean);

    cJSON *schema = cJSON_Parse("{\"type\":\"object\",\"properties\":{"
        "\"query\":{\"type\":\"string\"},"
        "\"limit\":{\"type\":\"integer\"},"
        "\"tags\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
        "\"folder\":{\"type\":\"string\"}"
        "},\"required\":[\"query\"]}");
    sds sig = edc_mcp_jsonrpc_param_signature(schema, 0);
    CHECK(strstr(sig, "query:string*") != NULL, "required param marked with *: '%s'", sig);
    CHECK(strstr(sig, "limit:integer") != NULL, "integer type spelled");
    CHECK(strstr(sig, "tags:string[]") != NULL, "array item type");
    CHECK(strstr(sig, "folder:string") != NULL, "optional param no star");
    sdsfree(sig);
    cJSON_Delete(schema);

    sig = edc_mcp_jsonrpc_param_signature(NULL, 0);
    CHECK(sdslen(sig) == 0, "no schema => empty signature");
    sdsfree(sig);

    /* Every type spelling and the enum branches (both the short enum and the >3 cap, plus a
     * non-string enum value). These are the branches sig_type can take. */
    schema = cJSON_Parse("{\"type\":\"object\",\"properties\":{"
        "\"b\":{\"type\":\"boolean\"},"
        "\"n\":{\"type\":\"number\"},"
        "\"o\":{\"type\":\"object\"},"
        "\"e\":{\"type\":\"string\",\"enum\":[\"a\",\"b\"]},"
        "\"long\":{\"type\":\"string\",\"enum\":[\"a\",\"b\",\"c\",\"d\",\"e\"]},"
        "\"odd\":{\"type\":\"string\",\"enum\":[1,\"x\"]},"
        "\"u\":{\"oneOf\":[{\"type\":\"string\"},{\"type\":\"integer\"}]},"
        "\"arr\":{\"type\":\"array\",\"items\":{\"type\":\"object\"}},"
        "\"any\":{}"
        "}}");
    sig = edc_mcp_jsonrpc_param_signature(schema, 0);
    CHECK(strstr(sig, "b:boolean") != NULL, "boolean type spelled");
    CHECK(strstr(sig, "n:number") != NULL, "number type spelled");
    CHECK(strstr(sig, "o:object") != NULL, "object type spelled");
    CHECK(strstr(sig, "e:string(a|b)") != NULL, "short enum spelled: '%s'", sig);
    CHECK(strstr(sig, "long:string(a|b|c)") != NULL, "enum capped at 3: '%s'", sig);
    CHECK(strstr(sig, "odd:string(?|x)") != NULL, "non-string enum value marked: '%s'", sig);
    CHECK(strstr(sig, "u:union") != NULL, "oneOf => union");
    CHECK(strstr(sig, "arr:object[]") != NULL, "array of object spelled");
    CHECK(strstr(sig, "any:any") != NULL, "typeless => any");
    sdsfree(sig);
    cJSON_Delete(schema);

    /* Max-length truncation. */
    schema = cJSON_Parse("{\"type\":\"object\",\"properties\":{"
        "\"aaaaaaaaaaaaaaaaaaaa\":{\"type\":\"string\"},"
        "\"bbbbbbbbbbbbbbbbbbbb\":{\"type\":\"string\"}}}");
    sig = edc_mcp_jsonrpc_param_signature(schema, 20);
    CHECK(sdslen(sig) <= 20, "signature respects max_len (got %zu)", sdslen(sig));
    sdsfree(sig);
    cJSON_Delete(schema);
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("test_mcp_jsonrpc\n");
    test_request_and_notify();
    test_lifecycle_helpers();
    test_parse_classify();
    test_content_to_text();
    test_tools_and_cursor();
    test_sanitize_and_signature();
    printf("\n=== %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
