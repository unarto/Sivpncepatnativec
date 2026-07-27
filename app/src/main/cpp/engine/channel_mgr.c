#include "engine.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#define BUF_SIZE 16384

typedef enum {
    SOCKS_GREETING,
    SOCKS_REQUEST,
    SOCKS_OPEN_CHANNEL,
    SOCKS_BRIDGING,
    SOCKS_CLOSED
} SocksState;

typedef struct ChannelNode {
    int fd;
    EventContext *ev_ctx;
    SocksState state;
    LIBSSH2_CHANNEL *ssh_channel;
    
    char dest_host[256];
    int dest_port;
    
    uint8_t rx_buf[BUF_SIZE];
    size_t rx_len;
    size_t rx_offset;
    
    uint8_t tx_buf[BUF_SIZE];
    size_t tx_len;
    size_t tx_offset;
    
    bool local_eof;
    bool remote_eof;
    bool ssh_eof_sent;
    
    struct ChannelNode *next;
} ChannelNode;

static int g_socks_server_fd = -1;
static EventContext *g_socks_ev_ctx = NULL;
static ChannelNode *g_channels = NULL;

static int set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void close_channel(ChannelNode *node) {
    if (node->state == SOCKS_CLOSED) return;
    node->state = SOCKS_CLOSED;
    
    if (node->ev_ctx) {
        ev_del(node->ev_ctx);
        node->ev_ctx = NULL;
    }
    if (node->fd != -1) {
        close(node->fd);
        node->fd = -1;
    }
}

static void free_closed_channels(void) {
    ChannelNode **curr = &g_channels;
    while (*curr) {
        if ((*curr)->state == SOCKS_CLOSED) {
            if ((*curr)->ssh_channel) {
                // Non-blocking close/free might be needed, but for simplicity, we just trigger free
                // In a perfect single-loop, we should poll EAGAIN on libssh2_channel_free
                libssh2_channel_free((*curr)->ssh_channel);
                (*curr)->ssh_channel = NULL;
            }
            ChannelNode *temp = *curr;
            *curr = (*curr)->next;
            free(temp);
        } else {
            curr = &(*curr)->next;
        }
    }
}

static void process_socks_greeting(ChannelNode *node) {
    if (node->tx_len > 0) return; // Wait for previous write
    
    uint8_t buf[256];
    ssize_t n = recv(node->fd, buf, sizeof(buf), 0);
    if (n <= 0) {
        if (errno != EAGAIN) close_channel(node);
        return;
    }
    
    if (buf[0] != 5) {
        close_channel(node);
        return;
    }
    
    // Reply NO AUTH REQUIRED
    node->rx_buf[0] = 5;
    node->rx_buf[1] = 0;
    send(node->fd, node->rx_buf, 2, 0);
    
    node->state = SOCKS_REQUEST;
}

static void process_socks_request(ChannelNode *node) {
    uint8_t buf[512];
    ssize_t n = recv(node->fd, buf, sizeof(buf), MSG_PEEK);
    if (n <= 0) {
        if (errno != EAGAIN) close_channel(node);
        return;
    }
    
    if (n < 4) return; // Need more data
    
    int atyp = buf[3];
    int req_len = 4;
    
    if (atyp == 1) req_len += 4 + 2; // IPv4 + Port
    else if (atyp == 3) req_len += 1 + buf[4] + 2; // Domain len + Domain + Port
    else if (atyp == 4) req_len += 16 + 2; // IPv6 + Port
    else { close_channel(node); return; }
    
    if (n < req_len) return; // Wait for full request
    
    // Consume request
    recv(node->fd, buf, req_len, 0);
    
    if (buf[1] != 1) { // Only CONNECT
        close_channel(node);
        return;
    }
    
    if (atyp == 1) {
        snprintf(node->dest_host, sizeof(node->dest_host), "%d.%d.%d.%d", buf[4], buf[5], buf[6], buf[7]);
        node->dest_port = (buf[8] << 8) | buf[9];
    } else if (atyp == 3) {
        int dlen = buf[4];
        memcpy(node->dest_host, buf + 5, dlen);
        node->dest_host[dlen] = '\0';
        node->dest_port = (buf[5+dlen] << 8) | buf[6+dlen];
    }
    
    node->state = SOCKS_OPEN_CHANNEL;
    sm_request_write();
}

static void process_channel_bridge(ChannelNode *node) {
    if (!node->ssh_channel || node->state != SOCKS_BRIDGING) return;
    
    // Read from local
    if (node->tx_len == 0 && !node->local_eof) {
        ssize_t n = recv(node->fd, node->tx_buf, BUF_SIZE, 0);
        if (n > 0) {
            node->tx_len = n;
            node->tx_offset = 0;
            sm_request_write();
        } else if (n == 0 || (n < 0 && errno != EAGAIN)) {
            node->local_eof = true;
            sm_request_write();
        }
    }
    
    // Write to local
    if (node->rx_len > 0) {
        ssize_t n = send(node->fd, node->rx_buf + node->rx_offset, node->rx_len, 0);
        if (n > 0) {
            node->rx_offset += n;
            node->rx_len -= n;
        } else if (n < 0 && errno != EAGAIN) {
            node->local_eof = true;
        }
    }
    
    if (node->local_eof && node->remote_eof && node->tx_len == 0 && node->rx_len == 0) {
        close_channel(node);
    }
}

static void client_event_cb(EventContext *ctx, uint32_t events) {
    ChannelNode *node = (ChannelNode*)ctx->data;
    if (events & EVENT_ERROR) {
        close_channel(node);
        return;
    }
    
    if (node->state == SOCKS_GREETING) process_socks_greeting(node);
    else if (node->state == SOCKS_REQUEST) process_socks_request(node);
    else if (node->state == SOCKS_BRIDGING) process_channel_bridge(node);
}

static void server_event_cb(EventContext *ctx, uint32_t events) {
    if (events & EVENT_READ) {
        struct sockaddr_in addr;
        socklen_t len = sizeof(addr);
        int client_fd = accept(ctx->fd, (struct sockaddr*)&addr, &len);
        if (client_fd >= 0) {
            set_nonblock(client_fd);
            
            ChannelNode *node = (ChannelNode*)calloc(1, sizeof(ChannelNode));
            node->fd = client_fd;
            node->state = SOCKS_GREETING;
            node->ev_ctx = ev_add(client_fd, EVENT_READ | EVENT_WRITE, client_event_cb, node);
            
            if (!node->ev_ctx) {
                close(client_fd);
                free(node);
            } else {
                node->next = g_channels;
                g_channels = node;
            }
        }
    }
}

void cm_init(void) {
    g_channels = NULL;
}

void cm_start_socks_server(int port) {
    g_socks_server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_socks_server_fd < 0) return;
    
    int opt = 1;
    setsockopt(g_socks_server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    set_nonblock(g_socks_server_fd);
    
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    
    if (bind(g_socks_server_fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
        if (listen(g_socks_server_fd, 100) == 0) {
            g_socks_ev_ctx = ev_add(g_socks_server_fd, EVENT_READ, server_event_cb, NULL);
            LOGI("SOCKS5 server started on port %d", port);
            return;
        }
    }
    close(g_socks_server_fd);
    g_socks_server_fd = -1;
}

void cm_stop_socks_server(void) {
    if (g_socks_ev_ctx) {
        ev_del(g_socks_ev_ctx);
        g_socks_ev_ctx = NULL;
    }
    if (g_socks_server_fd != -1) {
        close(g_socks_server_fd);
        g_socks_server_fd = -1;
    }
}

void cm_process_channels(void) {
    if (!sm_is_ready()) return;
    LIBSSH2_SESSION *session = sm_get_session();
    
    ChannelNode *node = g_channels;
    while (node) {
        if (node->state == SOCKS_OPEN_CHANNEL) {
            node->ssh_channel = libssh2_channel_direct_tcpip_ex(session, node->dest_host, node->dest_port, "127.0.0.1", 22);
            if (node->ssh_channel) {
                uint8_t rep[] = {0x05, 0x00, 0x00, 0x01, 0,0,0,0, 0,0};
                send(node->fd, rep, sizeof(rep), 0);
                node->state = SOCKS_BRIDGING;
            } else {
                int err = libssh2_session_last_error(session, NULL, NULL, 0);
                if (err != LIBSSH2_ERROR_EAGAIN) {
                    uint8_t rep[] = {0x05, 0x01, 0x00, 0x01, 0,0,0,0, 0,0};
                    send(node->fd, rep, sizeof(rep), 0);
                    close_channel(node);
                }
            }
        }
        
        if (node->state == SOCKS_BRIDGING) {
            // Write to SSH
            if (node->tx_len > 0) {
                ssize_t nw = libssh2_channel_write(node->ssh_channel, (const char*)node->tx_buf + node->tx_offset, node->tx_len);
                if (nw > 0) {
                    node->tx_offset += nw;
                    node->tx_len -= nw;
                } else if (nw != LIBSSH2_ERROR_EAGAIN) {
                    close_channel(node);
                }
            }
            
            // Read from SSH
            if (node->rx_len == 0 && !node->remote_eof) {
                ssize_t nr = libssh2_channel_read(node->ssh_channel, (char*)node->rx_buf, BUF_SIZE);
                if (nr > 0) {
                    node->rx_len = nr;
                    node->rx_offset = 0;
                    if (node->ev_ctx) ev_mod(node->ev_ctx, EVENT_READ | EVENT_WRITE);
                } else if (nr == 0) {
                    node->remote_eof = true;
                } else if (nr != LIBSSH2_ERROR_EAGAIN) {
                    close_channel(node);
                }
            }
            
            // Send EOF
            if (node->local_eof && node->tx_len == 0 && !node->ssh_eof_sent) {
                int rc = libssh2_channel_send_eof(node->ssh_channel);
                if (rc == 0) {
                    node->ssh_eof_sent = true;
                } else if (rc != LIBSSH2_ERROR_EAGAIN) {
                    close_channel(node);
                }
            }
            
            // Channel closure cleanup is handled in free_closed_channels
        }
        
        node = node->next;
    }
    
    free_closed_channels();
}

void cm_cleanup(void) {
    cm_stop_socks_server();
    ChannelNode *node = g_channels;
    while (node) {
        close_channel(node);
        node = node->next;
    }
    free_closed_channels();
}
