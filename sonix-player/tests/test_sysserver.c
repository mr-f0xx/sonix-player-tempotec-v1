#include "src/system/device/sysserver.h"
#include "src/system/core/utils.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

// Exercise the real client without requiring /var/run/sys_server on the host.
// The wrappers record the request bytes and return the daemon's bare OK reply.
static unsigned char sent[512];
static size_t sent_size;
static int send_calls;
static int close_calls;

int __wrap_socket(int domain, int type, int protocol) {
	assert(domain == AF_UNIX);
	assert(type == SOCK_STREAM);
	assert(protocol == 0);
	return 42;
}

int __wrap_connect(int fd, const struct sockaddr *address, socklen_t address_size) {
	assert(fd == 42);
	assert(address && address_size >= sizeof(struct sockaddr_un));
	const struct sockaddr_un *un = (const struct sockaddr_un *)address;
	assert(un->sun_family == AF_UNIX);
	assert(strcmp(un->sun_path, "/var/run/sys_server") == 0);
	return 0;
}

ssize_t __wrap_send(int fd, const void *data, size_t size, int flags) {
	assert(fd == 42);
	assert(flags == MSG_NOSIGNAL);
	assert(size <= sizeof(sent));
	memcpy(sent, data, size);
	sent_size = size;
	send_calls++;
	return (ssize_t)size;
}

ssize_t __wrap_recv(int fd, void *data, size_t size, int flags) {
	assert(fd == 42);
	assert(flags == 0);
	assert(size >= 2);
	memcpy(data, "OK", 2);
	return 2;
}

int __wrap_close(int fd) {
	assert(fd == 42);
	close_calls++;
	return 0;
}

// The notification listener is not under test; satisfy its unused reference.
void thread_be_background(const char *name) { (void)name; }

static void request_has_stock_wire_format(const char *command) {
	char reply[16] = "";
	sent_size = 0;
	send_calls = 0;
	close_calls = 0;

	assert(sysserver_request(command, reply, sizeof(reply)) == 0);
	assert(strcmp(reply, "OK") == 0);
	assert(send_calls == 1);
	assert(close_calls == 1);

	// Stock hiby_player sends strlen(command), not strlen(command) + 1.
	// sys_server zeroes its receive buffer, so it still sees a C string.
	assert(sent_size == strlen(command));
	assert(memcmp(sent, command, sent_size) == 0);
}

int main(void) {
	assert(unsetenv("SONIX_NO_SYSSERVER") == 0);

	// This is the reported phone -> V1 renderer path. Including the NUL made
	// stock sys_server's DLNA name escaping append a backslash before the NUL,
	// so its `dmrd -f "%s" &` shell command had an unterminated quote.
	request_has_stock_wire_format("DLNA:TURN_ON:TempoTec V1");

	// The shared client uses the same wire format for other daemon commands.
	request_has_stock_wire_format("MOUNT:MOUNT:/dev/mmcblk0p1 /mnt/sd_0");
	request_has_stock_wire_format("DLNA:TURN_OFF");

	puts("test_sysserver: ok");
	return 0;
}
