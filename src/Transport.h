#pragma once
#include "PCM.h"
#include <xpc/xpc.h>

void startTransport(const char *service, bool privileged);
void submitPCM(const Frame *pcm, size_t count);
void resetTransport(void);
int runRelay(const char *service, bool testing);
xpc_connection_t openReader(const char *service, bool privileged);
int pullPCM(xpc_connection_t connection, Frame frames[Slice], uint64_t *lost, bool selected);
