#ifndef PAYLOAD_FORMATTER_H
#define PAYLOAD_FORMATTER_H

#include "../engine/engine.h"

#ifdef __cplusplus
extern "C" {
#endif

void format_payload(const char *raw_payload, TunnelConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif // PAYLOAD_FORMATTER_H
