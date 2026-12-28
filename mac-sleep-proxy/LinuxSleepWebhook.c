// Included by LinuxSleepProxy.c. Only the mDNS event loop touches the lease table.
#include <event2/buffer.h>
#include <event2/event.h>
#include <event2/http.h>
#include <event2/keyvalq_struct.h>
#include <event2/thread.h>
#include <pthread.h>

enum { WebhookPort = 62454, WebhookTokenLength = 64 };
static int webhookChannel[2];
static struct event_base *webhookBase;
static struct evhttp *webhookHTTP;
static pthread_t webhookThread;

struct WebhookWake
{
    uint32_t id;
    uint32_t status;
};

static void LinuxSleepWebhookDispatch(int fd, void *context)
{
    struct WebhookWake wake;
    if (recv(fd, &wake, sizeof(wake), MSG_DONTWAIT) != sizeof(wake)) return;
    wake.status = LinuxSleepProxyRequestWake(context);
    if (send(fd, &wake, sizeof(wake), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(wake))
        LogMsg("Replying to webhook worker: %s", strerror(errno));
}

static int LinuxSleepWebhookRequestWake(void)
{
    static uint32_t nextID;
    struct WebhookWake wake = { .id = ++nextID };
    if (send(webhookChannel[1], &wake, sizeof(wake), MSG_DONTWAIT | MSG_NOSIGNAL) == sizeof(wake))
    {
        struct WebhookWake reply;
        // Ignore replies that arrived after a previous HTTP request timed out.
        while (recv(webhookChannel[1], &reply, sizeof(reply), 0) == sizeof(reply))
            if (reply.id == wake.id) return (int)reply.status;
    }
    LogMsg("No reply from the Sleep Proxy wake scheduler");
    return -1;
}

static mDNSBool LinuxSleepWebhookAuthorized(struct evkeyvalq *headers, const char *token)
{
    const char scheme[] = "Bearer ";
    mDNSBool seen = mDNSfalse, authorized = mDNSfalse;
    for (struct evkeyval *header = headers->tqh_first; header; header = header->next.tqe_next)
    {
        if (strcasecmp(header->key, "Authorization")) continue;
        const char *value = header->value;
        if (!seen && strlen(value) == sizeof(scheme) - 1 + WebhookTokenLength &&
            !strncasecmp(value, scheme, sizeof(scheme) - 1))
        {
            volatile unsigned int difference = 0;
            for (size_t i = 0; i < WebhookTokenLength; ++i)
                difference |= (unsigned char)value[sizeof(scheme) - 1 + i] ^ (unsigned char)token[i];
            authorized = difference == 0;
        }
        else authorized = mDNSfalse;
        seen = mDNStrue;
        for (volatile char *p = header->value; *p; ++p) *p = 0;
    }
    return authorized;
}

static void LinuxSleepWebhookHandle(struct evhttp_request *request, void *context)
{
    struct evkeyvalq *headers = evhttp_request_get_output_headers(request);
    mDNSBool authorized = LinuxSleepWebhookAuthorized(evhttp_request_get_input_headers(request), context);
    int code;
    const char *body;

    if (strcmp(evhttp_request_get_uri(request), "/wake"))
    {
        code = 404;
        body = "{\"status\":\"not_found\"}\n";
    }
    else if (evhttp_request_get_command(request) != EVHTTP_REQ_POST)
    {
        evhttp_add_header(headers, "Allow", "POST");
        code = 405;
        body = "{\"status\":\"method_not_allowed\"}\n";
    }
    else if (!authorized)
    {
        evhttp_add_header(headers, "WWW-Authenticate", "Bearer");
        code = 401;
        body = "{\"status\":\"unauthorized\"}\n";
    }
    else
    {
        switch (LinuxSleepWebhookRequestWake())
        {
            case WakeScheduled: code = 202; body = "{\"status\":\"wake_scheduled\"}\n"; break;
            case WakeSent: code = 202; body = "{\"status\":\"wake_sent\"}\n"; break;
            case WakeSendFailed: code = 503; body = "{\"status\":\"wake_send_failed\"}\n"; break;
            default: code = 503; body = "{\"status\":\"scheduler_unavailable\"}\n"; break;
        }
    }
    struct evbuffer *buffer = evbuffer_new();
    if (!buffer || evbuffer_add(buffer, body, strlen(body)) < 0)
    {
        LogMsg("Allocating wake webhook response failed");
        evhttp_send_error(request, 500, NULL);
    }
    else
    {
        evhttp_add_header(headers, "Cache-Control", "no-store");
        evhttp_add_header(headers, "Connection", "close");
        evhttp_add_header(headers, "X-Content-Type-Options", "nosniff");
        evhttp_send_reply(request, code, NULL, buffer);
    }
    if (buffer) evbuffer_free(buffer);
}

static void *LinuxSleepWebhookRun(void *context)
{
    if (event_base_dispatch(context) < 0)
    {
        LogMsg("Wake webhook event loop failed");
        exit(EXIT_FAILURE);
    }
    return NULL;
}

static mStatus LinuxSleepWebhookStart(mDNS *m, mDNSv4Addr addr)
{
    char *token = getenv("SLEEP_PROXY_WEBHOOK_TOKEN");
    if (!token) return mStatus_NoError;
    if (strlen(token) != WebhookTokenLength || strspn(token, "0123456789abcdef") != WebhookTokenLength)
    {
        LogMsg("SLEEP_PROXY_WEBHOOK_TOKEN must contain 64 lowercase hexadecimal characters");
        return mStatus_BadParamErr;
    }

    char ip[INET_ADDRSTRLEN];
    const struct timeval timeout = { .tv_sec = 2 };
    if (!inet_ntop(AF_INET, addr.b, ip, sizeof(ip)) ||
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, webhookChannel) < 0 ||
        setsockopt(webhookChannel[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
    {
        LogMsg("Preparing wake webhook: %s", strerror(errno));
        return mStatus_UnknownErr;
    }
    mStatus result = mDNSPosixAddFDToEventLoop(webhookChannel[0], LinuxSleepWebhookDispatch, m);
    if (result != mStatus_NoError) return result;

    if (evthread_use_pthreads() < 0 ||
        !(webhookBase = event_base_new()) || !(webhookHTTP = evhttp_new(webhookBase)))
    {
        LogMsg("Initializing wake webhook HTTP server failed");
        return mStatus_UnknownErr;
    }
    evhttp_set_max_headers_size(webhookHTTP, 4096);
    evhttp_set_max_body_size(webhookHTTP, 1024);
    evhttp_set_timeout(webhookHTTP, 5);
    evhttp_set_default_content_type(webhookHTTP, "application/json");
    evhttp_set_gencb(webhookHTTP, LinuxSleepWebhookHandle, token);
    if (evhttp_bind_socket(webhookHTTP, ip, WebhookPort) < 0)
    {
        LogMsg("Binding wake webhook on TCP port %d failed", WebhookPort);
        return mStatus_UnknownErr;
    }

    // POSIX mDNS handles process signals on its original thread.
    sigset_t all, previous;
    sigfillset(&all);
    int err = pthread_sigmask(SIG_BLOCK, &all, &previous);
    if (!err)
    {
        err = pthread_create(&webhookThread, NULL, LinuxSleepWebhookRun, webhookBase);
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
    }
    if (err)
    {
        LogMsg("Starting wake webhook worker: %s", strerror(err));
        return mStatus_UnknownErr;
    }
    LogMsg("Wake webhook listening on TCP port %d", WebhookPort);
    return mStatus_NoError;
}

void LinuxSleepProxyStopWebhook(void)
{
    if (!webhookBase) return;
    if (event_base_loopexit(webhookBase, NULL) < 0)
    {
        LogMsg("Stopping wake webhook event loop failed");
        exit(EXIT_FAILURE);
    }
    pthread_join(webhookThread, NULL);
    evhttp_free(webhookHTTP);
    event_base_free(webhookBase);
    mDNSPosixRemoveFDFromEventLoop(webhookChannel[0]);
    close(webhookChannel[0]);
    close(webhookChannel[1]);
}
