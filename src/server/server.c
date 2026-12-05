#include "server.h"

#include "conn.h"
#include "http.h"
#include "snapshot.h"
#include "mb_version.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <time.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

// Owns snapshot bytes until the worker's completion callback on the loop thread.
struct mb_snapshot_job {
    uv_work_t req;
    mb_server *server;
    mb_buf snapshot;
    char *path;
    bool ok;
};

static void on_stats_timer(uv_timer_t *timer);
static void on_snapshot_timer(uv_timer_t *timer);

static void tls_log_error(const char *what, const char *path) {
    char errbuf[256];
    const unsigned long code = ERR_get_error();
    if (code != 0) {
        ERR_error_string_n(code, errbuf, sizeof errbuf);
        fprintf(stderr, "tls: %s%s%s failed: %s\n", what, path == NULL ? "" : " ", path == NULL ? "" : path, errbuf);
    } else {
        fprintf(stderr, "tls: %s%s%s failed\n", what, path == NULL ? "" : " ", path == NULL ? "" : path);
    }
}

static SSL_CTX *tls_ctx_create(const char *cert_path, const char *key_path) {
    if (cert_path == NULL || key_path == NULL) {
        fprintf(stderr, "tls: --tls-cert and --tls-key must be configured together\n");
        return NULL;
    }
    if (!OPENSSL_init_ssl(0, NULL)) {
        tls_log_error("initialize OpenSSL", NULL);
        return NULL;
    }
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (ctx == NULL) {
        tls_log_error("create context", NULL);
        return NULL;
    }
    SSL_CTX_set_options(ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3);
    if (SSL_CTX_use_certificate_chain_file(ctx, cert_path) != 1) {
        tls_log_error("load certificate", cert_path);
        goto fail;
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, key_path, SSL_FILETYPE_PEM) != 1) {
        tls_log_error("load private key", key_path);
        goto fail;
    }
    if (SSL_CTX_check_private_key(ctx) != 1) {
        tls_log_error("check private key", key_path);
        goto fail;
    }
    fprintf(stderr, "info: tls: enabled cert=%s key=%s\n", cert_path, key_path);
    return ctx;

fail:
    SSL_CTX_free(ctx);
    return NULL;
}

static bool secret_matches_slice(const char *expected, mb_slice got) {
    if (expected == NULL) {
        return false;
    }
    const size_t expected_len = strlen(expected);
    if (expected_len != got.len) {
        return false;
    }
    size_t diff = 0;
    for (size_t i = 0; i < got.len; i += 1) {
        diff |= (size_t)((uint8_t)expected[i] ^ got.ptr[i]);
    }
    return diff == 0;
}

bool mb_auth_token_matches(const mb_auth_config *auth, mb_slice token) {
    return auth != NULL && auth->mode == MB_AUTH_TOKEN &&
           secret_matches_slice(auth->token, token);
}

bool mb_auth_user_pass_matches(const mb_auth_config *auth, mb_slice user, mb_slice pass) {
    return auth != NULL && auth->mode == MB_AUTH_USER_PASS &&
           secret_matches_slice(auth->user, user) &&
           secret_matches_slice(auth->pass, pass);
}

int64_t mb_wall_clock_ms(void) {
    uv_timeval64_t tv = {0};
    if (uv_gettimeofday(&tv) != 0) {
        return 0;
    }
    return tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static uint64_t add_clock_offset(uint64_t now_ms, int64_t offset_ms) {
    if (offset_ms >= 0) {
        const uint64_t add = (uint64_t)offset_ms;
        return now_ms > UINT64_MAX - add ? UINT64_MAX : now_ms + add;
    }
    const uint64_t sub = offset_ms == INT64_MIN ? (uint64_t)INT64_MAX + 1 : (uint64_t)(-offset_ms);
    return now_ms > sub ? now_ms - sub : 0;
}

uint64_t mb_server_patchbay_now_ms(mb_server *server) {
    return add_clock_offset(uv_now(&server->loop), server->patchbay_clock_offset_ms);
}

void mb_server_set_patchbay_clock_offset(mb_server *server, int64_t offset_ms) {
    if (server != NULL) {
        server->patchbay_clock_offset_ms = offset_ms;
    }
}

static void on_patchbay_timer(uv_timer_t *timer) {
    mb_server *server = timer->data;
    uv_update_time(&server->loop);
    (void)pb_program_tick(server->program, &server->router, mb_server_patchbay_now_ms(server), mb_wall_clock_ms(),
                          (pb_program_eval_options){0});
    mb_server_reschedule_patchbay_clock(server);
}

static bool publish_stat(mb_server *server, const char *subject, uint64_t value) {
    char payload[32];
    const int n = snprintf(payload, sizeof payload, "%" PRIu64, value);
    if (n < 0 || (size_t)n >= sizeof payload) {
        return false;
    }
    return mb_router_publish(&server->router,
                             (mb_slice){.ptr = (const uint8_t *)subject, .len = strlen(subject)},
                             (mb_slice){.ptr = (const uint8_t *)payload, .len = (size_t)n});
}

bool mb_server_emit_stats(mb_server *server) {
    if (server == NULL) {
        return false;
    }
    if (server->stats_refresh != NULL) {
        server->stats_refresh(server->stats_refresh_ctx);
    }
    bool ok = publish_stat(server, "$STATS.global.pubs", server->total_pubs);

    if (server->program != NULL) {
        char subject[64];
        for (size_t i = 0; i < server->program->len; i += 1) {
            const int emitted = snprintf(subject, sizeof subject, "$STATS.rules.%zu.emitted", i);
            if (emitted < 0 || (size_t)emitted >= sizeof subject ||
                !publish_stat(server, subject, server->program->rules[i].publishes_emitted)) {
                ok = false;
            }
            const int suppressed = snprintf(subject, sizeof subject, "$STATS.rules.%zu.suppressed", i);
            if (suppressed < 0 || (size_t)suppressed >= sizeof subject ||
                !publish_stat(server, subject, server->program->rules[i].publishes_suppressed)) {
                ok = false;
            }
        }
    }

    if (server->bridge_published != NULL && server->bridge_dropped != NULL) {
        ok = publish_stat(server, "$STATS.bridge.published", *server->bridge_published) && ok;
        ok = publish_stat(server, "$STATS.bridge.dropped", *server->bridge_dropped) && ok;
    }
    if (server->import_received != NULL && server->import_processed != NULL &&
        server->import_dropped != NULL && server->import_failed != NULL) {
        ok = publish_stat(server, "$STATS.import.received", *server->import_received) && ok;
        ok = publish_stat(server, "$STATS.import.processed", *server->import_processed) && ok;
        ok = publish_stat(server, "$STATS.import.dropped", *server->import_dropped) && ok;
        ok = publish_stat(server, "$STATS.import.failed", *server->import_failed) && ok;
    }
    return ok;
}

#define MB_CLOCK_REFRESH_PUBS 128u

static void clock_refresh(mb_server *server) {
    uv_update_time(&server->loop);
    server->clock_wall_ms = mb_wall_clock_ms();
}

void mb_server_clock_batch_begin(mb_server *server) {
    server->clock_batch = true;
    server->clock_stale = true;
}

void mb_server_clock_batch_end(mb_server *server) {
    server->clock_batch = false;
}

static bool format_utc(int64_t ms, char out[32]) {
    const time_t seconds = (time_t)(ms / 1000);
    struct tm tm = {0};
    return gmtime_r(&seconds, &tm) != NULL && strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm) != 0;
}

static bool monitoring_reply_allowed(mb_slice reply_to) {
    return reply_to.len != 0 && !mb_router_subject_has_lvc_prefix(reply_to) &&
           !mb_router_subject_has_stats_prefix(reply_to);
}

// A sample of process resource usage shared by discovery and VARZ.
typedef struct mb_resource_stats {
    size_t rss;
    unsigned int cores;
    double cpu;
} mb_resource_stats;

static double cpu_seconds(uv_timeval_t time) {
    return (double)time.tv_sec + (double)time.tv_usec / 1000000.0;
}

static mb_resource_stats sample_resources(mb_server *server) {
    mb_resource_stats stats = {.cores = uv_available_parallelism()};
    (void)uv_resident_set_memory(&stats.rss);

    const uint64_t now = uv_hrtime();
    const uint64_t elapsed = now - server->cpu_sample_hrtime;
    uv_rusage_t usage;
    // Reuse a recent CPU sample when discovery and VARZ are queried together.
    if (elapsed >= 100000000 && uv_getrusage(&usage) == 0) {
        const double seconds = cpu_seconds(usage.ru_utime) + cpu_seconds(usage.ru_stime);
        server->cpu_percent = (seconds - server->cpu_sample_seconds) * 1e11 / (double)elapsed;
        server->cpu_sample_seconds = seconds;
        server->cpu_sample_hrtime = now;
    }
    stats.cpu = server->cpu_percent;
    return stats;
}

// Discovery uses the NATS ServerStatsMsg shape.
static bool publish_server_ping(mb_server *server, mb_slice reply_to) {
    if (!monitoring_reply_allowed(reply_to)) {
        return true;
    }
    char now[32];
    char start[32];
    if (!format_utc(mb_wall_clock_ms(), now) || !format_utc(server->started_wall_ms, start)) {
        return false;
    }
    const mb_resource_stats resource = sample_resources(server);
    char json[1536];
    const int n = snprintf(json, sizeof json,
        "{\"server\":{\"name\":\"%s\",\"host\":\"%s\",\"id\":\"%s\",\"ver\":\"%s\","
        "\"tags\":[\"monoblok\"],\"jetstream\":false,\"flags\":0,\"time\":\"%s\"},"
        "\"statsz\":{\"start\":\"%s\",\"connections\":%zu,\"total_connections\":%" PRIu64 ","
        "\"subscriptions\":%zu,\"cores\":%u,\"cpu\":%.3f,\"mem\":%zu,"
        "\"received\":{\"msgs\":%" PRIu64 ",\"bytes\":%" PRIu64 "},"
        "\"sent\":{\"msgs\":%" PRIu64 ",\"bytes\":%" PRIu64 "},\"slow_consumers\":%" PRIu64 "}}",
        server->server_id, server->host, server->server_id, MB_VERSION, now, start,
        server->conn_count, server->next_client_id - 1, server->router.sub_count,
        resource.cores, resource.cpu, resource.rss, server->total_pubs, server->in_bytes,
        server->router.out_msgs, server->router.out_bytes, server->router.slow_consumers);
    if (n < 0 || (size_t)n >= sizeof json) {
        return false;
    }
    return mb_router_publish(&server->router, reply_to,
                             (mb_slice){.ptr = (const uint8_t *)json, .len = (size_t)n});
}

// A small NATS monitoring envelope, using only measurements this server owns.
static bool publish_varz(mb_server *server, mb_slice reply_to) {
    if (!monitoring_reply_allowed(reply_to)) {
        return true;
    }
    char now[32];
    char start[32];
    if (!format_utc(mb_wall_clock_ms(), now) || !format_utc(server->started_wall_ms, start)) {
        return false;
    }
    const uint64_t uptime = (uv_hrtime() - server->started_hrtime) / 1000000000u;
    const mb_resource_stats resource = sample_resources(server);
    char connect_urls[64] = "[]";
    if (strcmp(server->host, "0.0.0.0") != 0) {
        snprintf(connect_urls, sizeof connect_urls, "[\"%s:%u\"]", server->host, server->port);
    }
    char json[2048];
    const int n = snprintf(json, sizeof json,
        "{\"server\":{\"name\":\"%s\",\"host\":\"%s\",\"id\":\"%s\",\"ver\":\"%s\","
        "\"tags\":[\"monoblok\"],\"jetstream\":false,\"flags\":0,\"time\":\"%s\"},"
        "\"data\":{\"server_id\":\"%s\",\"server_name\":\"%s\",\"version\":\"%s\","
        "\"git_commit\":\"%s\",\"go\":\"%s\",\"build\":\"%s\","
        "\"server_type\":\"monoblok\",\"host\":\"%s\",\"port\":%u,"
        "\"auth_required\":%s,\"tls_required\":%s,\"connect_urls\":%s,"
        "\"max_connections\":%d,\"max_subscriptions\":%d,\"max_subscriptions_total\":%d,"
        "\"max_payload\":%d,\"max_control_line\":%d,\"max_pending\":%d,"
        "\"tls_timeout\":0,\"write_deadline\":0,"
        "\"start\":\"%s\",\"now\":\"%s\",\"uptime\":\"%" PRIu64 "s\",\"connections\":%zu,"
        "\"total_connections\":%" PRIu64 ",\"subscriptions\":%zu,"
        "\"cores\":%u,\"cpu\":%.3f,\"mem\":%zu,"
        "\"in_msgs\":%" PRIu64 ",\"in_bytes\":%" PRIu64 ","
        "\"out_msgs\":%" PRIu64 ",\"out_bytes\":%" PRIu64 ",\"slow_consumers\":%" PRIu64 "}}",
        server->server_id, server->host, server->server_id, MB_VERSION, now,
        server->server_id, server->server_id, MB_VERSION, MB_GIT_COMMIT, MB_VERSION_TEXT, MB_BUILD_INFO,
        server->host, server->port, server->auth.mode != MB_AUTH_NONE ? "true" : "false",
        server->tls_enabled ? "true" : "false", connect_urls,
        MB_MAX_CONNECTIONS, MB_MAX_SUBS_PER_CONN, MB_MAX_SUBS_TOTAL,
        MB_MAX_PAYLOAD, MB_MAX_CONTROL_LINE, MB_MAX_PENDING,
        start, now, uptime, server->conn_count, server->next_client_id - 1, server->router.sub_count,
        resource.cores, resource.cpu, resource.rss, server->total_pubs, server->in_bytes,
        server->router.out_msgs, server->router.out_bytes, server->router.slow_consumers);
    if (n < 0 || (size_t)n >= sizeof json) {
        return false;
    }
    return mb_router_publish(&server->router, reply_to,
                             (mb_slice){.ptr = (const uint8_t *)json, .len = (size_t)n});
}

static bool is_targeted_varz(const mb_server *server, mb_slice subject) {
    static const char prefix[] = "$SYS.REQ.SERVER.";
    static const char suffix[] = ".VARZ";
    const size_t id_len = sizeof server->server_id - 1;
    return subject.len == sizeof prefix - 1 + id_len + sizeof suffix - 1 &&
           memcmp(subject.ptr, prefix, sizeof prefix - 1) == 0 &&
           memcmp(subject.ptr + sizeof prefix - 1, server->server_id, id_len) == 0 &&
           memcmp(subject.ptr + sizeof prefix - 1 + id_len, suffix, sizeof suffix - 1) == 0;
}

// Subject and reply_to must already be validated by the caller (the NATS parser
// and the HTTP path decoder both do), so the router skips re-validating them.
mb_client_publish_status mb_server_client_publish(mb_server *server, mb_slice subject, mb_slice payload, mb_slice reply_to) {
    if (!server->client_pubs_enabled) {
        return MB_CLIENT_PUBLISH_DISABLED;
    }
    if (mb_router_subject_has_lvc_prefix(subject)) {
        return MB_CLIENT_PUBLISH_LVC_READ_ONLY;
    }
    if (mb_router_subject_has_stats_prefix(subject)) {
        return MB_CLIENT_PUBLISH_STATS_READ_ONLY;
    }
    if (!mb_router_publish_with_reply_and_options(&server->router, subject, payload, reply_to,
                                                  (mb_router_publish_options){.prevalidated = true})) {
        return MB_CLIENT_PUBLISH_ROUTER_FAILED;
    }
    server->total_pubs += 1;
    server->in_bytes += payload.len;
    static const char ping_subject[] = "$SYS.REQ.SERVER.PING";
    static const char varz_subject[] = "$SYS.REQ.SERVER.PING.VARZ";
    if (subject.len == sizeof ping_subject - 1 && memcmp(subject.ptr, ping_subject, sizeof ping_subject - 1) == 0 &&
        !publish_server_ping(server, reply_to)) {
        return MB_CLIENT_PUBLISH_ROUTER_FAILED;
    }
    if (((subject.len == sizeof varz_subject - 1 && memcmp(subject.ptr, varz_subject, sizeof varz_subject - 1) == 0) ||
         is_targeted_varz(server, subject)) && !publish_varz(server, reply_to)) {
        return MB_CLIENT_PUBLISH_ROUTER_FAILED;
    }
    if (server->program == NULL || server->program->len == 0) {
        return MB_CLIENT_PUBLISH_OK; // no rules: nothing needs a clock
    }
    if (!server->clock_batch || server->clock_stale || server->clock_budget == 0) {
        clock_refresh(server);
        server->clock_stale = false;
        server->clock_budget = MB_CLOCK_REFRESH_PUBS;
    }
    server->clock_budget -= 1;
    if (!pb_program_eval_publish(server->program, &server->router, subject, payload,
                                 mb_server_patchbay_now_ms(server), server->clock_wall_ms,
                                 (pb_program_eval_options){.reply_to = reply_to})) {
        return MB_CLIENT_PUBLISH_PATCHBAY_FAILED;
    }
    mb_server_reschedule_patchbay_clock(server);
    return MB_CLIENT_PUBLISH_OK;
}

static void on_stats_timer(uv_timer_t *timer) {
    mb_server *server = timer->data;
    if (server->closing) {
        return;
    }
    if (!mb_server_emit_stats(server)) {
        fprintf(stderr, "warn: stats: emit failed\n");
    }
}

static void snapshot_work_cb(uv_work_t *req) {
    mb_snapshot_job *job = req->data;
    job->ok = mb_snapshot_write_bytes(job->path, &job->snapshot);
}

static void snapshot_after_work_cb(uv_work_t *req, int status) {
    mb_snapshot_job *job = req->data;
    mb_server *server = job->server;
    if (status == UV_ECANCELED) {
        fprintf(stderr, "warn: snapshot: write canceled: %s\n", job->path);
    } else if (job->ok) {
        fprintf(stderr, "info: snapshot: wrote %zu lvc / rule-state to %s\n",
                mb_router_lvc_count(&server->router), job->path);
    } else {
        fprintf(stderr, "warn: snapshot: write failed: %s\n", job->path);
    }

    mb_buf_free(&job->snapshot);
    free(job->path);
    free(job);
    server->snapshot_job = NULL;
    server->snapshot_write_pending = false;
    if (!server->closing && server->snapshot_write_again) {
        server->snapshot_write_again = false;
        on_snapshot_timer(&server->snapshot_timer);
    }
}

static void on_snapshot_timer(uv_timer_t *timer) {
    mb_server *server = timer->data;
    if (server->closing || server->snapshot_path == NULL) {
        return;
    }
    if (server->snapshot_write_pending) {
        server->snapshot_write_again = true;
        return;
    }

    mb_snapshot_job *job = calloc(1, sizeof *job);
    if (job == NULL) {
        fprintf(stderr, "warn: snapshot: allocate job failed: %s\n", server->snapshot_path);
        return;
    }
    const size_t path_len = strlen(server->snapshot_path);
    job->path = malloc(path_len + 1);
    if (job->path == NULL) {
        free(job);
        fprintf(stderr, "warn: snapshot: allocate path failed: %s\n", server->snapshot_path);
        return;
    }
    memcpy(job->path, server->snapshot_path, path_len + 1);
    if (!mb_snapshot_build(&job->snapshot, &server->router, server->program)) {
        fprintf(stderr, "warn: snapshot: build failed: %s\n", server->snapshot_path);
        free(job->path);
        free(job);
        return;
    }

    job->req.data = job;
    job->server = server;
    server->snapshot_write_pending = true;
    server->snapshot_job = job;
    const int rc = uv_queue_work(&server->loop, &job->req, snapshot_work_cb, snapshot_after_work_cb);
    if (rc != 0) {
        server->snapshot_write_pending = false;
        server->snapshot_job = NULL;
        mb_buf_free(&job->snapshot);
        free(job->path);
        free(job);
        fprintf(stderr, "warn: snapshot: queue failed: %s\n", uv_strerror(rc));
    }
}

static void on_signal(uv_signal_t *handle, int signum) {
    mb_server *server = handle->data;
    fprintf(stderr, "info: received %s, shutting down\n", signum == SIGINT ? "SIGINT" : "SIGTERM");
    server->closing = true;
    server->snapshot_write_again = false;
    if (server->sigint_started) {
        uv_signal_stop(&server->sigint);
    }
    if (server->sigterm_started) {
        uv_signal_stop(&server->sigterm);
    }
    uv_stop(&server->loop);
}

void mb_server_reschedule_patchbay_clock(mb_server *server) {
    if (!server->patchbay_timer_started) {
        return;
    }
    uint64_t deadline = 0;
    if (!pb_program_next_clock_deadline(server->program, &deadline)) {
        uv_timer_stop(&server->patchbay_timer);
        return;
    }
    uv_update_time(&server->loop);
    const uint64_t now = mb_server_patchbay_now_ms(server);
    const uint64_t due = deadline <= now ? 0 : deadline - now;
    (void)uv_timer_start(&server->patchbay_timer, on_patchbay_timer, due, 0);
}

static void close_dropped_connection(uv_handle_t *handle) {
    free(handle);
}

static void drop_pending_connection(mb_server *server, uv_stream_t *listener) {
    uv_tcp_t *drop = calloc(1, sizeof *drop);
    if (drop == NULL) {
        return;
    }
    if (uv_tcp_init(&server->loop, drop) != 0) {
        free(drop);
        return;
    }
    if (uv_accept(listener, (uv_stream_t *)drop) == 0) {
        uv_close((uv_handle_t *)drop, close_dropped_connection);
        return;
    }
    uv_close((uv_handle_t *)drop, close_dropped_connection);
}

static void on_connection(uv_stream_t *listener, int status) {
    mb_server *server = listener->data;
    if (status < 0) {
        fprintf(stderr, "accept error: %s\n", uv_strerror(status));
        return;
    }
    if (server->closing) {
        return;
    }
    if (server->conn_count >= MB_MAX_CONNECTIONS) {
        fprintf(stderr, "warn: connection cap reached (%zu), dropping client\n", (size_t)MB_MAX_CONNECTIONS);
        drop_pending_connection(server, listener);
        return;
    }
    if (!mb_conn_create(server, listener)) {
        fprintf(stderr, "failed to create connection\n");
    }
}

static void make_server_id(char out[35]) {
    uint8_t bytes[16] = {0};
    if (uv_random(NULL, NULL, bytes, sizeof bytes, 0, NULL) != 0) {
        uintptr_t seed = (uintptr_t)out;
        for (size_t i = 0; i < sizeof bytes; i += 1) {
            seed = seed * 6364136223846793005ULL + 1;
            bytes[i] = (uint8_t)(seed >> 24);
        }
    }
    static const char hex[] = "0123456789ABCDEF";
    out[0] = 'M';
    out[1] = 'C';
    for (size_t i = 0; i < sizeof bytes; i += 1) {
        out[2 + i * 2] = hex[bytes[i] >> 4];
        out[3 + i * 2] = hex[bytes[i] & 0xf];
    }
    out[34] = '\0';
}

static void close_startup_handle(uv_handle_t *handle, void *arg) {
    (void)arg;
    if (!uv_is_closing(handle)) {
        uv_close(handle, NULL);
    }
}

bool mb_server_init(mb_server *server, const char *host, unsigned int port, pb_program *program,
                    bool lvc_enabled, const char *snapshot_path, uint64_t snapshot_every_ms,
                    uint64_t stats_tick_ms, bool client_pubs_enabled, bool trace,
                    const mb_auth_config *auth,
                    const char *tls_cert_path, const char *tls_key_path, bool listen_immediately) {
    *server = (mb_server){
        .host = host,
        .port = port,
        .program = program,
        .auth = auth == NULL ? (mb_auth_config){0} : *auth,
        .lvc_enabled = lvc_enabled,
        .snapshot_path = snapshot_path,
        .snapshot_every_ms = snapshot_every_ms,
        .stats_tick_ms = stats_tick_ms == 0 ? MB_DEFAULT_STATS_TICK_MS : stats_tick_ms,
        .client_pubs_enabled = client_pubs_enabled,
        .trace = trace,
    };
    if (tls_cert_path != NULL || tls_key_path != NULL) {
        server->tls_ctx = tls_ctx_create(tls_cert_path, tls_key_path);
        if (server->tls_ctx == NULL) {
            goto fail;
        }
        server->tls_enabled = true;
    }
    make_server_id(server->server_id);
    server->next_client_id = 1;
    mb_router_init(&server->router);
    if (lvc_enabled && program != NULL && program->lvc.len != 0) {
        mb_slice *filters = calloc(program->lvc.len, sizeof filters[0]);
        if (filters == NULL) {
            goto fail;
        }
        for (size_t i = 0; i < program->lvc.len; i += 1) {
            filters[i] = (mb_slice){.ptr = (const uint8_t *)program->lvc.filters[i].ptr,
                                    .len = program->lvc.filters[i].len};
        }
        const bool ok = mb_router_configure_lvc(&server->router, filters, program->lvc.len);
        free(filters);
        if (!ok) {
            goto fail;
        }
    } else {
        mb_router_disable_lvc(&server->router);
    }
    if (snapshot_path != NULL) {
        mb_snapshot_counts counts = {0};
        if (!mb_snapshot_load(snapshot_path, &server->router, program, &counts)) {
            goto fail;
        }
        fprintf(stderr, "info: snapshot: loaded %zu lvc / %zu rule-state entries from %s\n",
                counts.lvc, counts.rule_state, snapshot_path);
    }
    if (uv_loop_init(&server->loop) != 0) {
        goto fail;
    }
    server->started_hrtime = uv_hrtime();
    server->started_wall_ms = mb_wall_clock_ms();
    server->cpu_sample_hrtime = server->started_hrtime;
    uv_rusage_t usage;
    if (uv_getrusage(&usage) == 0) {
        server->cpu_sample_seconds = cpu_seconds(usage.ru_utime) + cpu_seconds(usage.ru_stime);
    }
    if (uv_tcp_init(&server->loop, &server->listener) != 0) {
        goto fail_loop;
    }
    server->listener.data = server;
    if (uv_signal_init(&server->loop, &server->sigint) != 0) {
        goto fail_loop;
    }
    server->sigint.data = server;
    if (uv_signal_start(&server->sigint, on_signal, SIGINT) != 0) {
        goto fail_loop;
    }
    server->sigint_started = true;
    if (uv_signal_init(&server->loop, &server->sigterm) != 0) {
        goto fail_loop;
    }
    server->sigterm.data = server;
    if (uv_signal_start(&server->sigterm, on_signal, SIGTERM) != 0) {
        goto fail_loop;
    }
    server->sigterm_started = true;
    if (program != NULL && program->uses_clock_timer) {
        if (uv_timer_init(&server->loop, &server->patchbay_timer) != 0) {
            goto fail_loop;
        }
        server->patchbay_timer.data = server;
        server->patchbay_timer_started = true;
    }
    if (uv_timer_init(&server->loop, &server->stats_timer) != 0) {
        goto fail_loop;
    }
    server->stats_timer.data = server;
    server->stats_timer_started = true;
    (void)uv_timer_start(&server->stats_timer, on_stats_timer, server->stats_tick_ms, server->stats_tick_ms);
    if (snapshot_path != NULL && snapshot_every_ms != 0) {
        if (uv_timer_init(&server->loop, &server->snapshot_timer) != 0) {
            goto fail_loop;
        }
        server->snapshot_timer.data = server;
        server->snapshot_timer_started = true;
        (void)uv_timer_start(&server->snapshot_timer, on_snapshot_timer, snapshot_every_ms, snapshot_every_ms);
    }

    struct sockaddr_in addr;
    const int ip_rc = uv_ip4_addr(host, (int)port, &addr);
    if (ip_rc != 0) {
        fprintf(stderr, "invalid address %s:%u: %s\n", host, port, uv_strerror(ip_rc));
        goto fail_loop;
    }
    const int bind_rc = uv_tcp_bind(&server->listener, (const struct sockaddr *)&addr, 0);
    if (bind_rc != 0) {
        fprintf(stderr, "bind failed: %s\n", uv_strerror(bind_rc));
        goto fail_loop;
    }
    if (!listen_immediately) {
        return true;
    }
    if (!mb_server_listen(server)) {
        goto fail_loop;
    }
    return true;

fail_loop:
    // Only this loop's startup handles exist; close even those not yet started.
    uv_walk(&server->loop, close_startup_handle, NULL);
    uv_run(&server->loop, UV_RUN_DEFAULT);
    uv_loop_close(&server->loop);
fail:
    SSL_CTX_free(server->tls_ctx);
    server->tls_ctx = NULL;
    server->tls_enabled = false;
    mb_router_free(&server->router);
    return false;
}

bool mb_server_listen(mb_server *server) {
    if (server->listener_started) {
        return true;
    }
    const int listen_rc = uv_listen((uv_stream_t *)&server->listener, 128, on_connection);
    if (listen_rc != 0) {
        fprintf(stderr, "listen failed: %s\n", uv_strerror(listen_rc));
        return false;
    }
    if (server->port == 0) {
        struct sockaddr_in addr;
        int addr_len = sizeof addr;
        const int name_rc = uv_tcp_getsockname(&server->listener, (struct sockaddr *)&addr, &addr_len);
        if (name_rc != 0) {
            fprintf(stderr, "listener address lookup failed: %s\n", uv_strerror(name_rc));
            return false;
        }
        server->port = ntohs(addr.sin_port);
    }
    server->listener_started = true;
    return true;
}

int mb_server_run(mb_server *server) {
    if (server->listener_started) {
        printf("monoblok listening on %s:%u\n", server->host, server->port);
        fflush(stdout);
    }
    if (server->http_listener_started) {
        printf("monoblok http listening on %s:%u\n", server->http_host, server->http_port);
        fflush(stdout);
    }
    return uv_run(&server->loop, UV_RUN_DEFAULT);
}

void mb_server_close(mb_server *server) {
    server->closing = true;
    server->snapshot_write_again = false;
    mb_http_close(server);
    while (server->conns != NULL) {
        mb_conn_begin_close(server->conns);
    }
    if (!uv_is_closing((uv_handle_t *)&server->listener)) {
        uv_close((uv_handle_t *)&server->listener, NULL);
    }
    if (server->patchbay_timer_started && !uv_is_closing((uv_handle_t *)&server->patchbay_timer)) {
        uv_close((uv_handle_t *)&server->patchbay_timer, NULL);
    }
    if (server->snapshot_timer_started && !uv_is_closing((uv_handle_t *)&server->snapshot_timer)) {
        uv_close((uv_handle_t *)&server->snapshot_timer, NULL);
    }
    if (server->stats_timer_started && !uv_is_closing((uv_handle_t *)&server->stats_timer)) {
        uv_close((uv_handle_t *)&server->stats_timer, NULL);
    }
    if (server->sigint_started && !uv_is_closing((uv_handle_t *)&server->sigint)) {
        uv_close((uv_handle_t *)&server->sigint, NULL);
    }
    if (server->sigterm_started && !uv_is_closing((uv_handle_t *)&server->sigterm)) {
        uv_close((uv_handle_t *)&server->sigterm, NULL);
    }
    if (server->snapshot_job != NULL) {
        (void)uv_cancel((uv_req_t *)&server->snapshot_job->req);
    }
    uv_run(&server->loop, UV_RUN_DEFAULT);
    while (server->snapshot_job != NULL) {
        if (uv_run(&server->loop, UV_RUN_DEFAULT) == 0) {
            break;
        }
    }
    if (server->snapshot_path != NULL) {
        if (mb_snapshot_write(server->snapshot_path, &server->router, server->program)) {
            fprintf(stderr, "info: shutdown: snapshot written (%zu lvc) to %s\n",
                    mb_router_lvc_count(&server->router), server->snapshot_path);
        } else {
            fprintf(stderr, "warn: shutdown: snapshot write failed: %s\n", server->snapshot_path);
        }
    }
    uv_loop_close(&server->loop);
    if (server->tls_ctx != NULL) {
        SSL_CTX_free(server->tls_ctx);
        server->tls_ctx = NULL;
        server->tls_enabled = false;
    }
    mb_router_free(&server->router);
}
