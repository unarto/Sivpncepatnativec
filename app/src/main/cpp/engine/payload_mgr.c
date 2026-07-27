#include "payload_mgr.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <mbedtls/ssl.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/error.h>
#include <mbedtls/debug.h>

static int g_remote_fd = -1;
static int g_local_fd = -1; // socketpair to libssh2
static EventContext *g_ev_ctx_local = NULL;
static EventContext *g_ev_ctx_remote = NULL;

static mbedtls_net_context g_server_fd;
static mbedtls_entropy_context g_entropy;
static mbedtls_ctr_drbg_context g_ctr_drbg;
static mbedtls_ssl_context g_ssl;
static mbedtls_ssl_config g_conf;
static bool g_use_tls = false;

static uint8_t g_buf_l2r[16384];
static size_t g_len_l2r = 0;
static size_t g_off_l2r = 0;

static uint8_t g_buf_r2l[16384];
static size_t g_len_r2l = 0;
static size_t g_off_r2l = 0;

static bool g_local_eof = false;
static bool g_remote_eof = false;

static void update_events(void) {
    if (g_local_eof && g_remote_eof) {
        pm_stop();
        return;
    }
    
    if (g_ev_ctx_local) {
        uint32_t ev = 0;
        if (g_len_l2r == 0 && !g_local_eof) ev |= EVENT_READ;
        if (g_len_r2l > 0) ev |= EVENT_WRITE;
        ev_mod(g_ev_ctx_local, ev);
    }
    
    if (g_ev_ctx_remote) {
        uint32_t ev = 0;
        if (g_len_r2l == 0 && !g_remote_eof) ev |= EVENT_READ;
        if (g_len_l2r > 0) ev |= EVENT_WRITE;
        ev_mod(g_ev_ctx_remote, ev);
    }
}

static void remote_cb(EventContext *ctx, uint32_t events) {
    if (events & EVENT_ERROR) {
        pm_stop();
        return;
    }
    
    if (events & EVENT_READ) {
        int ret = mbedtls_ssl_read(&g_ssl, g_buf_r2l, sizeof(g_buf_r2l));
        if (ret > 0) {
            g_len_r2l = ret;
            g_off_r2l = 0;
        } else if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            g_remote_eof = true;
        }
    }
    
    if (events & EVENT_WRITE && g_len_l2r > 0) {
        int ret = mbedtls_ssl_write(&g_ssl, g_buf_l2r + g_off_l2r, g_len_l2r);
        if (ret > 0) {
            g_off_l2r += ret;
            g_len_l2r -= ret;
        } else if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            g_remote_eof = true;
        }
    }
    
    update_events();
}

static void local_cb(EventContext *ctx, uint32_t events) {
    if (events & EVENT_ERROR) {
        pm_stop();
        return;
    }
    
    if (events & EVENT_READ) {
        int ret = read(g_local_fd, g_buf_l2r, sizeof(g_buf_l2r));
        if (ret > 0) {
            g_len_l2r = ret;
            g_off_l2r = 0;
        } else if (ret == 0 || (ret < 0 && errno != EAGAIN)) {
            g_local_eof = true;
        }
    }
    
    if (events & EVENT_WRITE && g_len_r2l > 0) {
        int ret = write(g_local_fd, g_buf_r2l + g_off_r2l, g_len_r2l);
        if (ret > 0) {
            g_off_r2l += ret;
            g_len_r2l -= ret;
        } else if (ret < 0 && errno != EAGAIN) {
            g_local_eof = true;
        }
    }
    
    update_events();
}

static int do_tls_handshake(int fd, const char *sni) {
    mbedtls_net_init(&g_server_fd);
    mbedtls_ssl_init(&g_ssl);
    mbedtls_ssl_config_init(&g_conf);
    mbedtls_ctr_drbg_init(&g_ctr_drbg);
    mbedtls_entropy_init(&g_entropy);

    g_server_fd.fd = fd;
    
    if (mbedtls_ctr_drbg_seed(&g_ctr_drbg, mbedtls_entropy_func, &g_entropy, (const unsigned char *)"sivpn", 5) != 0) {
        LOGE("mbedtls_ctr_drbg_seed failed");
        return -1;
    }
    
    if (mbedtls_ssl_config_defaults(&g_conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        LOGE("mbedtls_ssl_config_defaults failed");
        return -1;
    }
    
    mbedtls_ssl_conf_authmode(&g_conf, MBEDTLS_SSL_VERIFY_NONE); // We don't verify cert for custom SNI proxy
    mbedtls_ssl_conf_rng(&g_conf, mbedtls_ctr_drbg_random, &g_ctr_drbg);
    
    if (mbedtls_ssl_setup(&g_ssl, &g_conf) != 0) {
        LOGE("mbedtls_ssl_setup failed");
        return -1;
    }
    
    if (sni && sni[0] != '\0') {
        mbedtls_ssl_set_hostname(&g_ssl, sni);
    }
    
    mbedtls_ssl_set_bio(&g_ssl, &g_server_fd, mbedtls_net_send, mbedtls_net_recv, NULL);
    
    // Blocking handshake
    int ret;
    while ((ret = mbedtls_ssl_handshake(&g_ssl)) != 0) {
        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            LOGE("mbedtls_ssl_handshake failed: -0x%04x", -ret);
            return -1;
        }
    }
    
    LOGI("TLS Handshake OK");
    return 0;
}

int pm_start(const TunnelConfig *cfg) {
    if (!cfg->proxy_host[0]) {
        return -1; // No proxy configured, fallback to direct connect handled by session_mgr
    }

    struct addrinfo hints, *result;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", cfg->proxy_port);
    
    if (getaddrinfo(cfg->proxy_host, port_str, &hints, &result) != 0) {
        LOGE("Payload: Failed to resolve proxy host %s", cfg->proxy_host);
        return -1;
    }
    
    int sock = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (sock < 0) {
        freeaddrinfo(result);
        return -1;
    }
    
    // Blocking connect for simplicity during init
    int rc = connect(sock, result->ai_addr, result->ai_addrlen);
    freeaddrinfo(result);
    
    if (rc < 0) {
        LOGE("Payload: Failed to connect to proxy");
        close(sock);
        return -1;
    }
    
    g_use_tls = (cfg->tls_version > 0);
    if (g_use_tls) {
        if (do_tls_handshake(sock, cfg->sni) != 0) {
            close(sock);
            return -1;
        }
    }
    
    // Inject Payload Chunks
    if (cfg->num_payload_chunks > 0) {
        LOGI("Sending %d Payload Chunks", cfg->num_payload_chunks);
        for (int i = 0; i < cfg->num_payload_chunks; i++) {
            if (cfg->payload_chunks[i].content[0]) {
                if (g_use_tls) {
                    mbedtls_ssl_write(&g_ssl, (const unsigned char*)cfg->payload_chunks[i].content, strlen(cfg->payload_chunks[i].content));
                } else {
                    send(sock, cfg->payload_chunks[i].content, strlen(cfg->payload_chunks[i].content), 0);
                }
            }
            if (cfg->payload_chunks[i].split_type == SPLIT_DELAY) {
                usleep(1000000);
            } else if (cfg->payload_chunks[i].split_type == SPLIT_NORMAL) {
                usleep(200000);
            }
        }
        
        // Read response (blocking simple read)
        char resp[4096];
        int r = 0;
        if (g_use_tls) {
            r = mbedtls_ssl_read(&g_ssl, (unsigned char*)resp, sizeof(resp)-1);
        } else {
            r = recv(sock, resp, sizeof(resp)-1, 0);
        }
        
        if (r > 0) {
            resp[r] = '\0';
            LOGI("Payload Response: %s", resp);
            if (strstr(resp, "HTTP/") != NULL && strstr(resp, "200") == NULL && strstr(resp, "101") == NULL) {
                LOGE("Payload response failed: not 200/101");
                if (g_use_tls) {
                    mbedtls_ssl_free(&g_ssl);
                    mbedtls_ssl_config_free(&g_conf);
                    mbedtls_ctr_drbg_free(&g_ctr_drbg);
                    mbedtls_entropy_free(&g_entropy);
                    mbedtls_net_free(&g_server_fd);
                    g_use_tls = false;
                }
                close(sock);
                return -1;
            }
        } else {
            LOGE("Payload Response empty or failed");
            if (g_use_tls) {
                mbedtls_ssl_free(&g_ssl);
                mbedtls_ssl_config_free(&g_conf);
                mbedtls_ctr_drbg_free(&g_ctr_drbg);
                mbedtls_entropy_free(&g_entropy);
                mbedtls_net_free(&g_server_fd);
                g_use_tls = false;
            }
            close(sock);
            return -1;
        }
    }
    
    // Setup bridge
    if (g_use_tls) {
        int fds[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            LOGE("socketpair failed");
            mbedtls_ssl_free(&g_ssl);
            close(sock);
            return -1;
        }
        
        g_remote_fd = sock;
        g_local_fd = fds[0]; // event loop side
        
        int flags = fcntl(g_remote_fd, F_GETFL, 0);
        fcntl(g_remote_fd, F_SETFL, flags | O_NONBLOCK);
        flags = fcntl(g_local_fd, F_GETFL, 0);
        fcntl(g_local_fd, F_SETFL, flags | O_NONBLOCK);
        
        g_ev_ctx_local = ev_add(g_local_fd, EVENT_READ, local_cb, NULL);
        g_ev_ctx_remote = ev_add(g_remote_fd, EVENT_READ, remote_cb, NULL);
        
        g_len_l2r = g_len_r2l = 0;
        g_local_eof = g_remote_eof = false;
        
        return fds[1]; // libssh2 side
    } else {
        // Direct socket
        int flags = fcntl(sock, F_GETFL, 0);
        fcntl(sock, F_SETFL, flags | O_NONBLOCK);
        return sock;
    }
}

void pm_stop(void) {
    if (g_ev_ctx_local) { ev_del(g_ev_ctx_local); g_ev_ctx_local = NULL; }
    if (g_ev_ctx_remote) { ev_del(g_ev_ctx_remote); g_ev_ctx_remote = NULL; }
    if (g_local_fd != -1) { close(g_local_fd); g_local_fd = -1; }
    if (g_use_tls) {
        mbedtls_ssl_close_notify(&g_ssl);
        mbedtls_ssl_free(&g_ssl);
        mbedtls_ssl_config_free(&g_conf);
        mbedtls_ctr_drbg_free(&g_ctr_drbg);
        mbedtls_entropy_free(&g_entropy);
        mbedtls_net_free(&g_server_fd);
        g_use_tls = false;
    } else {
        if (g_remote_fd != -1) { close(g_remote_fd); g_remote_fd = -1; }
    }
}

void pm_process(void) {
    // Handled via event loop callbacks
}
