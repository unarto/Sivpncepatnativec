#include "payload_formatter.h"
#include <string>
#include <vector>
#include <sstream>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <algorithm>

extern "C" {

static std::string generateRandomString(int length) {
    const char charset[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::string result;
    result.resize(length);
    for (int i = 0; i < length; ++i) {
        result[i] = charset[rand() % (sizeof(charset) - 1)];
    }
    return result;
}

static std::string generateWsKey() {
    const char charset[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+/";
    std::string result;
    result.resize(24);
    for (int i = 0; i < 22; ++i) {
        result[i] = charset[rand() % 64];
    }
    result[22] = '=';
    result[23] = '=';
    return result;
}

static std::vector<std::string> splitString(const std::string& str, char delimiter) {
    std::vector<std::string> tokens;
    std::string token;
    std::istringstream tokenStream(str);
    while (std::getline(tokenStream, token, delimiter)) {
        tokens.push_back(token);
    }
    return tokens;
}

void format_payload(const char *raw_payload, TunnelConfig *cfg) {
    cfg->num_payload_chunks = 0;
    if (!raw_payload || strlen(raw_payload) == 0) {
        return; 
    }

    std::string payload = raw_payload;
    std::string current_chunk = "";
    
    std::string hostPort = std::string(cfg->host) + ":" + std::to_string(cfg->port);
    std::string hostNoPort = cfg->host;
    std::string sshPort = std::to_string(cfg->port);
    std::string protocol = "HTTP/1.1";
    std::string userAgent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64)";

    int rotateCounter = 0;

    size_t i = 0;
    size_t len = payload.length();
    while (i < len) {
        char ch = payload[i];
        
        if (ch == '[') {
            size_t closingIndex = payload.find(']', i);
            if (closingIndex != std::string::npos) {
                std::string tagContent = payload.substr(i + 1, closingIndex - i - 1);
                std::string tagLower = tagContent;
                std::transform(tagLower.begin(), tagLower.end(), tagLower.begin(), ::tolower);

                SplitType splitType = (SplitType)-1;
                if (tagLower == "split") splitType = SPLIT_NORMAL;
                else if (tagLower == "instant_split") splitType = SPLIT_INSTANT;
                else if (tagLower == "delay_split") splitType = SPLIT_DELAY;

                if ((int)splitType != -1) {
                    if (!current_chunk.empty()) {
                        if (cfg->num_payload_chunks < 16) {
                            strncpy(cfg->payload_chunks[cfg->num_payload_chunks].content, current_chunk.c_str(), 2047);
                            cfg->payload_chunks[cfg->num_payload_chunks].split_type = splitType;
                            cfg->num_payload_chunks++;
                        }
                        current_chunk.clear();
                    } else if (cfg->num_payload_chunks > 0) {
                        cfg->payload_chunks[cfg->num_payload_chunks - 1].split_type = splitType;
                    }
                    i = closingIndex + 1;
                    continue;
                }

                std::string replacement = "";
                bool matched = true;

                if (tagLower == "host_port") replacement = hostPort;
                else if (tagLower == "host" || tagLower == "real_host" || tagLower == "host_no_port") replacement = hostNoPort;
                else if (tagLower == "port") replacement = sshPort;
                else if (tagLower == "protocol" || tagLower == "http_version") replacement = protocol;
                else if (tagLower == "method") replacement = "CONNECT";
                else if (tagLower == "path") replacement = "/";
                else if (tagLower == "ua" || tagLower == "user-agent") replacement = userAgent;
                else if (tagLower == "raw") replacement = "CONNECT " + hostPort + " " + protocol + "\r\n\r\n";
                else if (tagLower == "netdata") replacement = "CONNECT " + hostPort + " " + protocol + "\r\n";
                else if (tagLower == "websocket_key") replacement = generateWsKey();
                else if (tagLower == "websocket_version") replacement = "13";
                else if (tagLower == "websocket_extensions") replacement = "permessage-deflate; client_max_window_bits";
                else if (tagLower == "crlf") replacement = "\r\n";
                else if (tagLower == "lfcr") replacement = "\n\r";
                else if (tagLower == "cr") replacement = "\r";
                else if (tagLower == "lf") replacement = "\n";
                else if (tagLower == "random") replacement = generateRandomString(6);
                else if (tagLower.find("random=") == 0) {
                    std::vector<std::string> opts = splitString(tagContent.substr(7), ',');
                    if (!opts.empty()) replacement = opts[rand() % opts.size()];
                }
                else if (tagLower == "rotate") replacement = generateRandomString(6);
                else if (tagLower.find("rotate=") == 0) {
                    std::vector<std::string> opts = splitString(tagContent.substr(7), ',');
                    if (!opts.empty()) {
                        replacement = opts[rotateCounter % opts.size()];
                        rotateCounter++;
                    }
                } else {
                    matched = false;
                }

                if (matched) {
                    current_chunk += replacement;
                    i = closingIndex + 1;
                    continue;
                }
            }
        }
        
        if (ch == '\\' && i + 1 < len) {
            if (i + 3 < len && payload[i+1] == 'r' && payload[i+2] == '\\' && payload[i+3] == 'n') {
                current_chunk += "\r\n"; i += 4; continue;
            }
            if (i + 3 < len && payload[i+1] == 'n' && payload[i+2] == '\\' && payload[i+3] == 'r') {
                current_chunk += "\n\r"; i += 4; continue;
            }
            char next = payload[i+1];
            if (next == 'r') { current_chunk += "\r"; i += 2; continue; }
            if (next == 'n') { current_chunk += "\n"; i += 2; continue; }
            if (next == 't') { current_chunk += "\t"; i += 2; continue; }
            if (next == '\\') { current_chunk += "\\"; i += 2; continue; }
        }
        
        current_chunk += ch;
        i++;
    }

    if (!current_chunk.empty() && cfg->num_payload_chunks < 16) {
        strncpy(cfg->payload_chunks[cfg->num_payload_chunks].content, current_chunk.c_str(), 2047);
        cfg->payload_chunks[cfg->num_payload_chunks].split_type = SPLIT_NORMAL;
        cfg->num_payload_chunks++;
    }
}

}
