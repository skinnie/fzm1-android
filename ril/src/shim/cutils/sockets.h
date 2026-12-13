#pragma once
#include <sys/cdefs.h>
#define ANDROID_SOCKET_NAMESPACE_ABSTRACT 0
#define ANDROID_SOCKET_NAMESPACE_RESERVED 1
#define ANDROID_SOCKET_NAMESPACE_FILESYSTEM 2
__BEGIN_DECLS
int socket_local_client(const char *name, int namespaceId, int type);
int socket_network_client(const char *host, int port, int type);
__END_DECLS
