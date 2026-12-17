// Which <device> element of a device description counts as the renderer, and
// what is read out of it -- the parse half of cast discovery, tested without
// sockets. Issue #583: an AVR (every HEOS product among them) answers the
// MediaRenderer search with a vendor-rooted description and carries the
// renderer inside <deviceList>, so "the first deviceType in the file" is not
// the renderer and the first serviceList in the file may not be its either.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/decode/decode.h"
#include "src/system/net/wifi.h"
#include "src/system/remote/dlna.h"
#include "src/system/remote/dlna_cast.h"

// -- what dlna_cast.c links against; none of it is reached from these tests --

bool dlna_cache_dir(char *out, size_t size) {
	if (out && size) out[0] = '\0';
	return false;
}

decoder_t *decoder_open(const char *filepath, decode_format_t format) {
	(void)filepath;
	(void)format;
	return NULL;
}

void decoder_close(decoder_t *dec) { (void)dec; }

int decoder_channels(const decoder_t *dec) {
	(void)dec;
	return 2;
}

int decoder_sample_rate(const decoder_t *dec) {
	(void)dec;
	return 44100;
}

uint64_t decoder_read_pcm_frames_s16(decoder_t *dec, uint64_t frame_count, short *pBuffer) {
	(void)dec;
	(void)frame_count;
	(void)pBuffer;
	return 0;
}

bool wifi_interface_address(char *out, size_t size) {
	if (!out || size < 10) return false;
	snprintf(out, size, "127.0.0.1");
	return true;
}

void wifi_get_status(wifi_status_t *out) {
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->state = WIFI_STATE_CONNECTED;
	snprintf(out->ip, sizeof(out->ip), "127.0.0.1");
}

// -- checks -----------------------------------------------------------------

static int failures = 0;

static void expect_str(const char *what, const char *got, const char *want) {
	if (strcmp(got, want) != 0) {
		fprintf(stderr, "FAIL: %s:\n  got  \"%s\"\n  want \"%s\"\n", what, got, want);
		failures++;
	}
}

static void expect_true(const char *what, bool ok) {
	if (!ok) {
		fprintf(stderr, "FAIL: %s: returned false\n", what);
		failures++;
	}
}

// The shape that has always worked: the root device itself is the renderer.
static const char ROOT_XML[] =
"<?xml version=\"1.0\"?>\n"
"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
"<specVersion><major>1</major><minor>0</minor></specVersion>\n"
"<device>\n"
"<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>\n"
"<friendlyName>Sonix Test Renderer</friendlyName>\n"
"<serviceList>\n"
"<service>\n"
"<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>\n"
"<controlURL>http://192.168.1.50:1400/media/renderer.xml</controlURL>\n"
"<eventSubURL>http://192.168.1.50:1400/media/renderer.xml/event</eventSubURL>\n"
"<SCPDURL>http://192.168.1.50:1400/media/renderer.xml/scpd</SCPDURL>\n"
"</service>\n"
"<service>\n"
"<serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>\n"
"<controlURL>http://192.168.1.50:1400/media/connection.xml</controlURL>\n"
"<eventSubURL>http://192.168.1.50:1400/media/connection.xml/event</eventSubURL>\n"
"<SCPDURL>http://192.168.1.50:1400/media/connection.xml/scpd</SCPDURL>\n"
"</service>\n"
"</serviceList>\n"
"</device>\n"
"</root>\n";

// Issue #583, Denon AVR-X2800H (HEOS): vendor-rooted, no serviceList of its
// own, the MediaRenderer inside <deviceList> -- behind another embedded
// device that has a serviceList of its own, so "first serviceList in the
// file" belongs to the wrong device, and behind a decoy serviceList on the
// root as well.
static const char DENON_XML[] =
"<?xml version=\"1.0\"?>\n"
"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
"<specVersion><major>1</major><minor>0</minor></specVersion>\n"
"<device>\n"
"<deviceType>urn:schemas-denon-com:device:AiosDevice:1</deviceType>\n"
"<friendlyName>Denon AVR root</friendlyName>\n"
"<UDN>uuid:denon-root</UDN>\n"
"<serviceList>\n"
"<service>\n"
"<serviceType>urn:schemas-upnp-org:service:VendorFoo:1</serviceType>\n"
"<controlURL>/root/decoy</controlURL>\n"
"</service>\n"
"</serviceList>\n"
"<deviceList>\n"
"<device>\n"
"<deviceType>urn:schemas-upnp-org:device:MediaServer:1</deviceType>\n"
"<friendlyName>AVR media server</friendlyName>\n"
"<serviceList>\n"
"<service>\n"
"<serviceType>urn:schemas-upnp-org:service:ContentDirectory:1</serviceType>\n"
"<controlURL>/server/cd</controlURL>\n"
"</service>\n"
"</serviceList>\n"
"</device>\n"
"<device>\n"
"<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>\n"
"<friendlyName>Denon AVR-X2800H</friendlyName>\n"
"<UDN>uuid:AVR-X2800H</UDN>\n"
"<serviceList>\n"
"<service>\n"
"<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>\n"
"<controlURL>/AVTransport/control.xml</controlURL>\n"
"<eventSubURL>/AVTransport/event.xml</eventSubURL>\n"
"<SCPDURL>/AVTransport/scpd.xml</SCPDURL>\n"
"</service>\n"
"<service>\n"
"<serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>\n"
"<controlURL>/ConnectionManager/control.xml</controlURL>\n"
"<eventSubURL>/ConnectionManager/event.xml</eventSubURL>\n"
"<SCPDURL>/ConnectionManager/scpd.xml</SCPDURL>\n"
"</service>\n"
"</serviceList>\n"
"</device>\n"
"</deviceList>\n"
"</device>\n"
"</root>\n";

// The same embedded renderer reached through an entity-encoded name and a
// document-relative controlURL, resolved against the description URL the way
// the issue asks for.
static const char RELATIVE_XML[] =
"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
"<device>\n"
"<deviceType>urn:schemas-denon-com:device:AiosDevice:1</deviceType>\n"
"<deviceList>\n"
"<device>\n"
"<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>\n"
"<friendlyName>Denon &amp; Friends AVR</friendlyName>\n"
"<serviceList>\n"
"<service>\n"
"<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>\n"
"<controlURL>AVTransport/control.xml</controlURL>\n"
"</service>\n"
"</serviceList>\n"
"</device>\n"
"</deviceList>\n"
"</device>\n"
"</root>\n";

// A vendor root with no renderer anywhere in it: nothing to cast to.
static const char SERVER_ONLY_XML[] =
"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
"<device>\n"
"<deviceType>urn:schemas-denon-com:device:AiosDevice:1</deviceType>\n"
"<friendlyName>Denon AVR root</friendlyName>\n"
"<deviceList>\n"
"<device>\n"
"<deviceType>urn:schemas-upnp-org:device:MediaServer:1</deviceType>\n"
"<friendlyName>AVR media server</friendlyName>\n"
"<serviceList>\n"
"<service>\n"
"<serviceType>urn:schemas-upnp-org:service:ContentDirectory:1</serviceType>\n"
"<controlURL>/server/cd</controlURL>\n"
"</service>\n"
"</serviceList>\n"
"</device>\n"
"</deviceList>\n"
"</device>\n"
"</root>\n";

// An embedded device that claims MediaRenderer but brings no serviceList: the
// record cannot be built from it, and nothing else in the file may stand in.
static const char NO_SERVICES_XML[] =
"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
"<device>\n"
"<deviceType>urn:schemas-denon-com:device:AiosDevice:1</deviceType>\n"
"<deviceList>\n"
"<device>\n"
"<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>\n"
"<friendlyName>Denon AVR-X2800H</friendlyName>\n"
"</device>\n"
"</deviceList>\n"
"</device>\n"
"</root>\n";

int main(void) {
	setvbuf(stdout, NULL, _IOLBF, 0);

	// Root renderer, the pre-#583 shape: unchanged behaviour.
	dlna_cast_renderer_t r;
	memset(&r, 0, sizeof(r));
	expect_true("root renderer parses", dlna_cast_parse_description(ROOT_XML, "http://192.168.1.50:1400/desc.xml", &r));
	expect_str("root name", r.name, "Sonix Test Renderer");
	expect_str("root control", r.control_url, "http://192.168.1.50:1400/media/renderer.xml");
	expect_str("root service type", r.service_type, "urn:schemas-upnp-org:service:AVTransport:1");
	expect_str("root manager", r.manager_url, "http://192.168.1.50:1400/media/connection.xml");
	expect_str("root manager type", r.manager_type, "urn:schemas-upnp-org:service:ConnectionManager:1");

	// The issue's shape: renderer embedded in the vendor root's deviceList.
	memset(&r, 0, sizeof(r));
	expect_true("embedded renderer parses", dlna_cast_parse_description(DENON_XML, "http://192.168.0.105:60006/upnp/desc/aios_device/aios_device.xml", &r));
	expect_str("embedded name", r.name, "Denon AVR-X2800H");
	expect_str("embedded control", r.control_url, "http://192.168.0.105:60006/AVTransport/control.xml");
	expect_str("embedded service type", r.service_type, "urn:schemas-upnp-org:service:AVTransport:1");
	expect_str("embedded manager", r.manager_url, "http://192.168.0.105:60006/ConnectionManager/control.xml");
	expect_str("embedded location", r.location, "http://192.168.0.105:60006/upnp/desc/aios_device/aios_device.xml");

	// Entity-encoded name, document-relative controlURL resolved against the
	// description URL (its directory), not against the origin.
	memset(&r, 0, sizeof(r));
	expect_true("relative control parses", dlna_cast_parse_description(RELATIVE_XML, "http://192.168.0.105:60006/upnp/desc/aios_device/aios_device.xml", &r));
	expect_str("relative name unescaped", r.name, "Denon & Friends AVR");
	expect_str("relative control resolved", r.control_url, "http://192.168.0.105:60006/upnp/desc/aios_device/AVTransport/control.xml");
	expect_str("no manager left over", r.manager_url, "");

	// No MediaRenderer in the file: reject rather than adopt the first device.
	memset(&r, 0, sizeof(r));
	expect_true("server-only description rejected", !dlna_cast_parse_description(SERVER_ONLY_XML, "http://192.168.0.105:60006/upnp/desc/aios_device/aios_device.xml", &r));

	// Renderer without a serviceList: unusable, and no other device's list
	// may stand in for it.
	memset(&r, 0, sizeof(r));
	expect_true("serviceless renderer rejected", !dlna_cast_parse_description(NO_SERVICES_XML, "http://192.168.0.105:60006/upnp/desc/aios_device/aios_device.xml", &r));

	// NULL arguments are not a description.
	expect_true("NULL xml rejected", !dlna_cast_parse_description(NULL, "http://x/d.xml", &r));
	expect_true("NULL out rejected", !dlna_cast_parse_description(ROOT_XML, "http://x/d.xml", NULL));

	if (failures) {
		fprintf(stderr, "dlna_cast_description: %d check(s) failed\n", failures);
		return 1;
	}
	puts("dlna_cast_description: all checks passed");
	return 0;
}
