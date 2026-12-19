/*
 * Tests that libvncclient keeps one zlib stream per encoding, as servers do:
 * a scripted server sends a ZRLE rectangle, then a Zlib one (its own, fresh
 * stream), then ZRLE again (continuing ZRLE's stream). macOS Screen Sharing
 * switches between the two when a client changes its encodings mid-session.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include <rfb/rfbclient.h>

#define W 16
#define H 16
#define MAX_SCRIPT 65536

typedef struct {
	unsigned char data[MAX_SCRIPT];
	unsigned int len, sent;
} Script;

static int scriptTag;

static rfbSocket script_connect(rfbClient* client, const char* hostname, int port)
{
	return RFB_INVALID_SOCKET;
}

static int script_recv(rfbClient* client, char* buf, unsigned int len)
{
	Script* s = rfbClientGetClientData(client, &scriptTag);
	unsigned int n = s->len - s->sent;

	if(n == 0) {
		errno = EAGAIN;
		return -1;
	}
	if(n > len)
		n = len;
	memcpy(buf, s->data + s->sent, n);
	s->sent += n;
	return n;
}

static rfbBool script_send(rfbClient* client, const char* buf, unsigned int len)
{
	return TRUE;
}

static void script_close(rfbClient* client)
{
}

static int script_wait(rfbClient* client, unsigned int usecs)
{
	return 0;
}

static const rfbSocketOps scriptOps = {
	script_connect,
	script_recv,
	script_send,
	script_close,
	script_wait
};

static void put16(Script* s, unsigned int v)
{
	s->data[s->len++] = (v >> 8) & 0xff;
	s->data[s->len++] = v & 0xff;
}

static void put32(Script* s, uint32_t v)
{
	put16(s, v >> 16);
	put16(s, v & 0xffff);
}

/* One FramebufferUpdate with one W x H rectangle: the encoding's 4-byte
   length, then what deflating raw with zs (Z_SYNC_FLUSH, as servers do)
   gives. */
static void put_update(Script* s, int32_t encoding, z_stream* zs, unsigned char* raw, unsigned int rawLen)
{
	unsigned char out[8192];
	unsigned int outLen;

	zs->next_in = raw;
	zs->avail_in = rawLen;
	zs->next_out = out;
	zs->avail_out = sizeof(out);
	if(deflate(zs, Z_SYNC_FLUSH) != Z_OK || zs->avail_in != 0) {
		fprintf(stderr, "deflate failed\n");
		exit(1);
	}
	outLen = sizeof(out) - zs->avail_out;

	s->data[s->len++] = rfbFramebufferUpdate;
	s->data[s->len++] = 0;
	put16(s, 1);
	put16(s, 0); put16(s, 0); put16(s, W); put16(s, H);
	put32(s, (uint32_t)encoding);
	put32(s, outLen);
	memcpy(s->data + s->len, out, outLen);
	s->len += outLen;
}

int main(int argc, char** argv)
{
	rfbClient* client = rfbGetClient(8,3,4);
	Script* s = calloc(1, sizeof(Script));
	z_stream zrle, zlib;
	/* ZRLE: one 64x64 tile covers the rectangle; solid (subencoding 1) in
	   a 3-byte CPIXEL, as for 32 bpp depth 24 */
	unsigned char zrleTile[2][4] = { { 1, 0x11, 0x22, 0x33 }, { 1, 0x44, 0x55, 0x66 } };
	unsigned char zlibRaw[W * H * 4];
	int i, ret = 0;

	if(!client || !s)
		return 1;

	memset(&zrle, 0, sizeof(zrle));
	memset(&zlib, 0, sizeof(zlib));
	if(deflateInit(&zrle, Z_DEFAULT_COMPRESSION) != Z_OK || deflateInit(&zlib, Z_DEFAULT_COMPRESSION) != Z_OK)
		return 1;
	for(i = 0; i < (int)sizeof(zlibRaw); i++)
		zlibRaw[i] = (unsigned char)(i * 7);

	put_update(s, rfbEncodingZRLE, &zrle, zrleTile[0], 4);
	put_update(s, rfbEncodingZlib, &zlib, zlibRaw, sizeof(zlibRaw));
	put_update(s, rfbEncodingZRLE, &zrle, zrleTile[1], 4);
	deflateEnd(&zrle);
	deflateEnd(&zlib);

	client->width = W;
	client->height = H;
	client->frameBuffer = calloc(W * H, 4);
	rfbClientSetClientData(client, &scriptTag, s);
	rfbClientSetSocketOps(client, &scriptOps);
	/* anything valid: the transport does not use it */
	client->sock = 0;
	client->readTimeout = 1;

	if(!HandleRFBServerMessage(client)) {
		fprintf(stderr, "first ZRLE update failed\n");
		ret = 1;
	} else if(!HandleRFBServerMessage(client)) {
		fprintf(stderr, "Zlib update after ZRLE failed\n");
		ret = 1;
	} else if(memcmp(client->frameBuffer, zlibRaw, sizeof(zlibRaw))) {
		fprintf(stderr, "Zlib update after ZRLE decoded wrongly\n");
		ret = 1;
	} else if(!HandleRFBServerMessage(client)) {
		fprintf(stderr, "ZRLE update after Zlib failed\n");
		ret = 1;
	} else if(memcmp(client->frameBuffer, zrleTile[1] + 1, 3)) {
		fprintf(stderr, "ZRLE update after Zlib decoded wrongly\n");
		ret = 1;
	}

	free(client->frameBuffer);
	client->frameBuffer = NULL;
	rfbClientCleanup(client);
	free(s);

	return ret;
}
