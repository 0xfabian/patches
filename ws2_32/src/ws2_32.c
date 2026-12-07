#define _GNU_SOURCE
#include <arpa/inet.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>
#include <iat_patch.h>
#include "patch_diagnostics.h"

/* Offline Winsock backend. No host sockets, DNS, or NSS lookups. */
typedef uint64_t win_socket;
#define WIN_INVALID_SOCKET UINT64_MAX

enum {
    WIN_AF_UNSPEC = 0,
    WIN_AF_INET = 2,
    WIN_SOCK_STREAM = 1,
    WIN_SOCK_DGRAM = 2,
    WIN_IPPROTO_TCP = 6,
    WIN_IPPROTO_UDP = 17,
    WIN_AI_PASSIVE = 1,
    WIN_AI_CANONNAME = 2,
    WIN_AI_NUMERICHOST = 4,
    WIN_AI_NUMERICSERV = 8,
    WIN_WSAEFAULT = 10014,
    WIN_WSAEINVAL = 10022,
    WIN_WSAENOTSOCK = 10038,
    WIN_WSAESOCKTNOSUPPORT = 10044,
    WIN_WSAEAFNOSUPPORT = 10047,
    WIN_WSAENETDOWN = 10050,
    WIN_WSAVERNOTSUPPORTED = 10092,
    WIN_WSANOTINITIALISED = 10093,
    WIN_WSATYPE_NOT_FOUND = 10109,
    WIN_WSAHOST_NOT_FOUND = 11001,
    WIN_WSA_NOT_ENOUGH_MEMORY = 8,
};

struct winsock_data {
    uint16_t version, high_version, max_sockets, max_udp_datagram;
    const char *vendor_info;
    char description[257], system_status[129];
};
struct win_sockaddr_in {
    uint16_t family, port;
    uint32_t address;
    uint8_t zero[8];
};
struct win_addrinfo {
    int32_t flags, family, socktype, protocol;
    uint64_t addrlen;
    char *canonname;
    struct win_sockaddr_in *addr;
    struct win_addrinfo *next;
};
struct win_hostent {
    char *name;
    char **aliases;
    int16_t addrtype, length;
    char **addr_list;
};
struct win_fd_set {
    uint32_t count;
    uint32_t padding;
    win_socket sockets[64]; /* Caller may compile with a larger FD_SETSIZE. */
};
struct win_timeval {
    int32_t sec, usec;
};

_Static_assert(sizeof(struct winsock_data) == 408, "WSADATA size");
_Static_assert(offsetof(struct winsock_data, description) == 16, "WSADATA description");
_Static_assert(sizeof(struct win_sockaddr_in) == 16, "sockaddr_in size");
_Static_assert(sizeof(struct win_addrinfo) == 48, "ADDRINFOA size");
_Static_assert(offsetof(struct win_addrinfo, addr) == 32, "ADDRINFOA ai_addr");
_Static_assert(sizeof(struct win_hostent) == 32, "hostent size");
_Static_assert(offsetof(struct win_hostent, addr_list) == 24, "hostent h_addr_list");
_Static_assert(offsetof(struct win_fd_set, sockets) == 8, "fd_set socket offset");
_Static_assert(sizeof(struct win_timeval) == 8, "Windows timeval size");

/* Partial: this is not yet shared with the guest TEB GetLastError slot. */
static _Thread_local int32_t wsa_error;
static atomic_bool started;
static __attribute__((sysv_abi, noipa)) int32_t fail(int32_t error)
{
    wsa_error = error;
    PATCH_LOG(warn, "Winsock offline failure: error=%d caller=%p", error, __builtin_return_address(0));
    return -1;
}
static __attribute__((sysv_abi, noipa)) int32_t lookup_error(int32_t error)
{
    wsa_error = error;
    PATCH_LOG(warn, "Winsock lookup failed: error=%d caller=%p", error, __builtin_return_address(0));
    return error;
}
static bool is_started(void)
{
    return atomic_load_explicit(&started, memory_order_relaxed);
}
static int32_t socket_error(void)
{
    return fail(is_started() ? WIN_WSAENOTSOCK : WIN_WSANOTINITIALISED);
}
static __attribute__((sysv_abi, noipa)) int32_t host_wsa_error(void)
{
    return wsa_error;
}
static int32_t PE_MS_ABI ws_get_last_error(void)
{
    return host_wsa_error();
}

static int32_t PE_MS_ABI WSAStartup(uint16_t requested, struct winsock_data *data)
{
    unsigned major = requested & 0xffu, minor = requested >> 8;
    if (!data)
        PATCH_RETURN_ERROR(WIN_WSAEFAULT);
    if (major != 2 || minor > 2)
        PATCH_RETURN_ERROR(WIN_WSAVERNOTSUPPORTED);
    memset(data, 0, sizeof(*data));
    data->version = requested;
    data->high_version = UINT16_C(0x0202);
    memcpy(data->description, "Offline Winsock compatibility layer", sizeof("Offline Winsock compatibility layer"));
    memcpy(data->system_status, "Running", sizeof("Running"));
    atomic_store_explicit(&started, true, memory_order_relaxed);
    return 0;
}

static uint16_t PE_MS_ABI ws_htons(uint16_t value)
{
    return htons(value);
}
static uint32_t PE_MS_ABI ws_inet_addr(const char *name)
{
    return name ? inet_addr(name) : UINT32_MAX;
}
static int32_t PE_MS_ABI ws_fd_is_set(win_socket s, const struct win_fd_set *set)
{
    if (!set)
        return 0;
    /* Use the actual count, not Linux FD_ISSET or a hardcoded FD_SETSIZE. */
    const unsigned char *p = (const unsigned char *)set + offsetof(struct win_fd_set, sockets);
    for (uint32_t i = 0; i < set->count; ++i) {
        win_socket candidate;
        memcpy(&candidate, p + (size_t)i * sizeof(candidate), sizeof(candidate));
        if (candidate == s)
            return 1;
    }
    return 0;
}
static int32_t PE_MS_ABI ws_gethostname(char *name, int32_t len)
{
    static const char hostname[] = "localhost";
    if (!is_started())
        return fail(WIN_WSANOTINITIALISED);
    if (!name || len < (int32_t)sizeof(hostname))
        return fail(WIN_WSAEFAULT);
    memcpy(name, hostname, sizeof(hostname));
    return 0;
}

/* Resolve only the synthetic hostname or a numeric IPv4 literal. */
static bool resolve_ipv4(const char *node, bool numeric_only, uint32_t *address)
{
    if (!node)
        return false;
    if (!numeric_only && strcasecmp(node, "localhost") == 0) {
        *address = htonl(UINT32_C(0x7f000001));
        return true;
    }
    struct in_addr native;
    if (inet_pton(AF_INET, node, &native) != 1)
        return false;
    *address = native.s_addr;
    return true;
}

static _Thread_local struct {
    struct win_hostent host;
    char name[256];
    char *aliases[1];
    char *addresses[2];
    uint32_t address;
} host_result;

static __attribute__((sysv_abi, noipa)) struct win_hostent *host_gethostbyname(const char *name)
{
    if (!is_started()) {
        fail(WIN_WSANOTINITIALISED);
        return NULL;
    }
    uint32_t address;
    if (!name || !resolve_ipv4(name, false, &address)) {
        fail(WIN_WSAHOST_NOT_FOUND);
        return NULL;
    }
    memset(&host_result, 0, sizeof(host_result));
    size_t len = strlen(name);
    if (len >= sizeof(host_result.name)) {
        fail(WIN_WSAHOST_NOT_FOUND);
        return NULL;
    }
    memcpy(host_result.name, name, len + 1);
    host_result.address = address;
    host_result.addresses[0] = (char *)&host_result.address;
    host_result.host = (struct win_hostent){host_result.name, host_result.aliases,
                                            WIN_AF_INET, 4, host_result.addresses};
    return &host_result.host;
}

static struct win_hostent *PE_MS_ABI ws_gethostbyname(const char *name)
{
    return host_gethostbyname(name);
}

static void PE_MS_ABI ws_freeaddrinfo(struct win_addrinfo *p)
{
    while (p) {
        struct win_addrinfo *next = p->next;
        free(p->canonname);
        free(p->addr);
        free(p);
        p = next;
    }
}
static bool parse_port(const char *service, uint16_t *port)
{
    unsigned value = 0;
    if (service) {
        if (!*service)
            return false;
        for (; *service; ++service) {
            if (*service < '0' || *service > '9')
                return false;
            value = value * 10 + (unsigned)(*service - '0');
            if (value > 65535)
                return false;
        }
    }
    *port = htons((uint16_t)value);
    return true;
}
static int32_t PE_MS_ABI ws_getaddrinfo(const char *node, const char *service,
                                        const struct win_addrinfo *hints, struct win_addrinfo **out)
{
    if (!out)
        return lookup_error(WIN_WSAEFAULT);
    *out = NULL;
    if (!is_started())
        return lookup_error(WIN_WSANOTINITIALISED);
    if (!node && !service)
        return lookup_error(WIN_WSAHOST_NOT_FOUND);
    int32_t flags = hints ? hints->flags : 0;
    int32_t family = hints ? hints->family : 0;
    int32_t type = hints ? hints->socktype : 0;
    int32_t protocol = hints ? hints->protocol : 0;
    if (flags & ~(WIN_AI_PASSIVE | WIN_AI_CANONNAME | WIN_AI_NUMERICHOST | WIN_AI_NUMERICSERV))
        return lookup_error(WIN_WSAEINVAL);
    if (family != WIN_AF_UNSPEC && family != WIN_AF_INET)
        return lookup_error(WIN_WSAEAFNOSUPPORT);
    if (type != 0 && type != WIN_SOCK_STREAM && type != WIN_SOCK_DGRAM)
        return lookup_error(WIN_WSAESOCKTNOSUPPORT);
    if (protocol != 0 && protocol != WIN_IPPROTO_TCP && protocol != WIN_IPPROTO_UDP)
        return lookup_error(WIN_WSAESOCKTNOSUPPORT);
    uint16_t port;
    if (!parse_port(service, &port))
        return lookup_error(WIN_WSATYPE_NOT_FOUND);
    uint32_t address = htonl((flags & WIN_AI_PASSIVE) ? 0 : UINT32_C(0x7f000001));
    if (node && !resolve_ipv4(node, (flags & WIN_AI_NUMERICHOST) != 0, &address))
        return lookup_error(WIN_WSAHOST_NOT_FOUND);
    struct win_addrinfo **tail = out;
    for (int32_t t = WIN_SOCK_STREAM; t <= WIN_SOCK_DGRAM; ++t) {
        int32_t proto = t == WIN_SOCK_STREAM ? WIN_IPPROTO_TCP : WIN_IPPROTO_UDP;
        if ((type && type != t) || (protocol && protocol != proto))
            continue;
        struct win_addrinfo *p = calloc(1, sizeof(*p));
        if (!p)
            goto oom;
        *tail = p;
        p->family = WIN_AF_INET;
        p->socktype = t;
        p->protocol = proto;
        p->addrlen = sizeof(*p->addr);
        p->addr = calloc(1, sizeof(*p->addr));
        if (!p->addr)
            goto oom;
        *p->addr = (struct win_sockaddr_in){.family = WIN_AF_INET, .port = port, .address = address};
        if (tail == out && node && (flags & WIN_AI_CANONNAME)) {
            p->canonname = strdup(node);
            if (!p->canonname)
                goto oom;
        }
        tail = &p->next;
    }
    if (!*out)
        return lookup_error(WIN_WSAESOCKTNOSUPPORT);
    return 0;
oom:
    ws_freeaddrinfo(*out);
    *out = NULL;
    return lookup_error(WIN_WSA_NOT_ENOUGH_MEMORY);
}

/* No socket handles are ever issued. All socket consumers fail consistently. */
static win_socket PE_MS_ABI ws_socket(int32_t af, int32_t type, int32_t protocol)
{
    (void)af;
    (void)type;
    (void)protocol;
    fail(is_started() ? WIN_WSAENETDOWN : WIN_WSANOTINITIALISED);
    return WIN_INVALID_SOCKET;
}
static win_socket PE_MS_ABI ws_accept(win_socket s, void *addr, int32_t *len)
{
    (void)s;
    (void)addr;
    (void)len;
    socket_error();
    return WIN_INVALID_SOCKET;
}
static int32_t PE_MS_ABI ws_bind(win_socket s, const void *addr, int32_t len)
{
    (void)s;
    (void)addr;
    (void)len;
    return socket_error();
}
static int32_t PE_MS_ABI ws_closesocket(win_socket s)
{
    (void)s;
    return socket_error();
}
static int32_t PE_MS_ABI ws_connect(win_socket s, const void *addr, int32_t len)
{
    (void)s;
    (void)addr;
    (void)len;
    return socket_error();
}
static int32_t PE_MS_ABI ws_getsockname(win_socket s, void *addr, int32_t *len)
{
    (void)s;
    (void)addr;
    (void)len;
    return socket_error();
}
static int32_t PE_MS_ABI ws_getsockopt(win_socket s, int32_t level, int32_t opt, char *val, int32_t *len)
{
    (void)s;
    (void)level;
    (void)opt;
    (void)val;
    (void)len;
    return socket_error();
}
static int32_t PE_MS_ABI ws_ioctlsocket(win_socket s, int32_t cmd, uint32_t *arg)
{
    (void)s;
    (void)cmd;
    (void)arg;
    return socket_error();
}
static int32_t PE_MS_ABI ws_listen(win_socket s, int32_t backlog)
{
    (void)s;
    (void)backlog;
    return socket_error();
}
static int32_t PE_MS_ABI ws_recv(win_socket s, char *buf, int32_t len, int32_t flags)
{
    (void)s;
    (void)buf;
    (void)len;
    (void)flags;
    return socket_error();
}
static int32_t PE_MS_ABI ws_recvfrom(win_socket s, char *buf, int32_t len, int32_t flags, void *from, int32_t *fromlen)
{
    (void)s;
    (void)buf;
    (void)len;
    (void)flags;
    (void)from;
    (void)fromlen;
    return socket_error();
}
static int32_t PE_MS_ABI ws_select(int32_t nfds, struct win_fd_set *r, struct win_fd_set *w, struct win_fd_set *e, const struct win_timeval *timeout)
{
    (void)nfds;
    (void)timeout;
    if (!is_started())
        return fail(WIN_WSANOTINITIALISED);
    if ((!r || !r->count) && (!w || !w->count) && (!e || !e->count))
        return fail(WIN_WSAEINVAL);
    return fail(WIN_WSAENOTSOCK);
}
static int32_t PE_MS_ABI ws_send(win_socket s, const char *buf, int32_t len, int32_t flags)
{
    (void)s;
    (void)buf;
    (void)len;
    (void)flags;
    return socket_error();
}
static int32_t PE_MS_ABI ws_sendto(win_socket s, const char *buf, int32_t len, int32_t flags, const void *to, int32_t tolen)
{
    (void)s;
    (void)buf;
    (void)len;
    (void)flags;
    (void)to;
    (void)tolen;
    return socket_error();
}
static int32_t PE_MS_ABI ws_setsockopt(win_socket s, int32_t level, int32_t opt, const char *val, int32_t len)
{
    (void)s;
    (void)level;
    (void)opt;
    (void)val;
    (void)len;
    return socket_error();
}
static int32_t PE_MS_ABI ws_shutdown(win_socket s, int32_t how)
{
    (void)s;
    (void)how;
    return socket_error();
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 1, ws_accept, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 2, ws_bind, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 3, ws_closesocket, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 4, ws_connect, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 6, ws_getsockname, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 7, ws_getsockopt, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 9, ws_htons, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 10, ws_ioctlsocket, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 11, ws_inet_addr, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 13, ws_listen, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 16, ws_recv, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 17, ws_recvfrom, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 18, ws_select, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 19, ws_send, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 20, ws_sendto, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 21, ws_setsockopt, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 22, ws_shutdown, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 23, ws_socket, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 52, ws_gethostbyname, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 57, ws_gethostname, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 111, ws_get_last_error, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 115, WSAStartup, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 151, ws_fd_is_set, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("WS2_32.dll", "getaddrinfo", ws_getaddrinfo, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("WS2_32.dll", "freeaddrinfo", ws_freeaddrinfo, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};
IAT_PATCH_MODULE(exports);
