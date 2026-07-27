#include "config_manager.h"
#include <MMKV/MMKV.h>
#include <string.h>
#include <string>
#include "payload_formatter.h"

extern "C" {

void config_manager_init(void) {
    // MMKV is already initialized in Kotlin.
}

bool config_manager_read_config(TunnelConfig *cfg) {
    if (!cfg) return false;
    memset(cfg, 0, sizeof(TunnelConfig));

    MMKV *mmkv = MMKV::defaultMMKV();
    if (!mmkv) return false;

    std::string str_val;

    if (mmkv->getString("ssh_host", str_val)) {
        strncpy(cfg->host, str_val.c_str(), sizeof(cfg->host) - 1);
    }
    cfg->port = mmkv->getInt32("ssh_port", 22);

    if (mmkv->getString("ssh_username", str_val)) {
        strncpy(cfg->user, str_val.c_str(), sizeof(cfg->user) - 1);
    }

    if (mmkv->getString("ssh_password", str_val)) {
        strncpy(cfg->pass, str_val.c_str(), sizeof(cfg->pass) - 1);
    }

    if (mmkv->getString("ssh_fingerprint", str_val)) {
        strncpy(cfg->fingerprint, str_val.c_str(), sizeof(cfg->fingerprint) - 1);
    }

    if (mmkv->getString("known_hosts_path", str_val)) {
        strncpy(cfg->known_hosts_path, str_val.c_str(), sizeof(cfg->known_hosts_path) - 1);
    }

    cfg->socks_port = mmkv->getInt32("hev_socks5_port", 1080);
    
    if (mmkv->getString("proxy_host", str_val)) {
        strncpy(cfg->proxy_host, str_val.c_str(), sizeof(cfg->proxy_host) - 1);
    cfg->proxy_port = mmkv->getInt32("proxy_port", 0);

    if (mmkv->getString("payload", str_val)) {
        format_payload(str_val.c_str(), cfg);
    } else {
        cfg->num_payload_chunks = 0;
    }


    }

    if (mmkv->getString("sni", str_val)) {
        strncpy(cfg->sni, str_val.c_str(), sizeof(cfg->sni) - 1);
    }

    cfg->tls_version = mmkv->getInt32("tls_version_int", cfg->sni[0] != '\0' ? 1 : 0);
    cfg->auto_ping = mmkv->getBool("auto_ping", false);

    return true;
}

}
