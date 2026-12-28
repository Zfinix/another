// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Sends video to a live streaming site over RTMP, encrypted when the address says rtmps. Every call
// blocks, so it belongs on a thread of its own.

#pragma once

#include <SDL3/SDL.h>

#include <curl/curl.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
typedef SOCKET RtmpSocket;
#define RTMP_NO_SOCKET INVALID_SOCKET
#define rtmp_poll WSAPoll
#define rtmp_close_socket closesocket
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int RtmpSocket;
#define RTMP_NO_SOCKET (-1)
#define rtmp_poll poll
#define rtmp_close_socket close
#endif

#define RTMP_TIMEOUT_S 10
#define RTMP_CHUNK 4096
#define RTMP_MOST_MESSAGE (1 << 20)
#define RTMP_MOST_CHANNELS 64
#define RTMP_HANDSHAKE 1536

enum
{
	RTMP_SET_CHUNK = 1,
	RTMP_ACKNOWLEDGE = 3,
	RTMP_CONTROL = 4,
	RTMP_WINDOW = 5,
	RTMP_AUDIO = 8,
	RTMP_VIDEO = 9,
	RTMP_DATA = 18,
	RTMP_COMMAND = 20,
};

typedef enum
{
	RTMP_READY,
	RTMP_UNREACHABLE,
	RTMP_REFUSED,
} RtmpResult;

// Bytes that grow

typedef struct
{
	uint8_t *data;
	size_t size;
	size_t capacity;
} Bytes;

static void bytes_free(Bytes *bytes)
{
	free(bytes->data);
	*bytes = (Bytes){ 0 };
}

/// Makes room at the end and returns it.
static uint8_t *bytes_grow(Bytes *bytes, size_t more)
{
	if(bytes->size + more > bytes->capacity)
	{
		bytes->capacity = SDL_max(bytes->capacity * 2, bytes->size + more + 64);
		bytes->data = realloc(bytes->data, bytes->capacity);
		if(!bytes->data)
			abort();
	}
	bytes->size += more;
	return bytes->data + bytes->size - more;
}

static void bytes_add(Bytes *bytes, const void *data, size_t size)
{
	if(size)
		memcpy(bytes_grow(bytes, size), data, size);
}

/// Adds a number with its biggest byte first.
static void bytes_put(Bytes *bytes, uint32_t value, int count)
{
	uint8_t *at = bytes_grow(bytes, (size_t)count);
	for(int i = count - 1; i >= 0; i--, value >>= 8)
		at[i] = (uint8_t)value;
}

static uint32_t bytes_get(const uint8_t *data, int count)
{
	uint32_t value = 0;
	for(int i = 0; i < count; i++)
		value = value << 8 | data[i];
	return value;
}

// The connection

typedef struct
{
	uint32_t length;
	uint8_t type;
	uint32_t delta;
	Bytes message;
} RtmpChannel;

typedef struct
{
	RtmpSocket fd;
	SSL_CTX *context;
	SSL *ssl;
	uint32_t stream;
	uint32_t chunk_in;
	uint32_t window;
	uint32_t received;
	uint32_t acknowledged;
	RtmpChannel channels[RTMP_MOST_CHANNELS];
	/// Set by what the site answers.
	bool connected;
	bool publishing;
	bool refused;
} Rtmp;

static void rtmp_close(Rtmp *rtmp)
{
	SSL_free(rtmp->ssl);
	SSL_CTX_free(rtmp->context);
	if(rtmp->fd != RTMP_NO_SOCKET)
		rtmp_close_socket(rtmp->fd);
	for(int i = 0; i < RTMP_MOST_CHANNELS; i++)
		bytes_free(&rtmp->channels[i].message);
	rtmp->ssl = NULL;
	rtmp->context = NULL;
	rtmp->fd = RTMP_NO_SOCKET;
}

static bool rtmp_write(Rtmp *rtmp, const void *data, size_t size)
{
	const uint8_t *at = data;
	while(size > 0)
	{
		int most = (int)SDL_min(size, INT_MAX);
		int written = rtmp->ssl ? SSL_write(rtmp->ssl, at, most) : (int)send(rtmp->fd, (const char *)at, most, 0);
		if(written < 0 && !rtmp->ssl && errno == EINTR)
			continue;
		if(written <= 0)
			return false;
		at += written;
		size -= (size_t)written;
	}
	return true;
}

static bool rtmp_read(Rtmp *rtmp, void *data, size_t size)
{
	uint8_t *at = data;
	rtmp->received += (uint32_t)size;
	while(size > 0)
	{
		int most = (int)SDL_min(size, INT_MAX);
		int got = rtmp->ssl ? SSL_read(rtmp->ssl, at, most) : (int)recv(rtmp->fd, (char *)at, most, 0);
		if(got < 0 && !rtmp->ssl && errno == EINTR)
			continue;
		if(got <= 0)
			return false;
		at += got;
		size -= (size_t)got;
	}
	return true;
}

static bool rtmp_send(Rtmp *rtmp, uint8_t channel, uint8_t type, uint32_t time, uint32_t stream, const uint8_t *message, size_t size)
{
	bool extended = time >= 0xffffff;
	Bytes out = { 0 };
	bytes_put(&out, channel, 1);
	bytes_put(&out, extended ? 0xffffff : time, 3);
	bytes_put(&out, (uint32_t)size, 3);
	bytes_put(&out, type, 1);
	bytes_add(&out, (uint8_t[]){ (uint8_t)stream, (uint8_t)(stream >> 8), (uint8_t)(stream >> 16), (uint8_t)(stream >> 24) }, 4);
	if(extended)
		bytes_put(&out, time, 4);
	for(size_t at = 0; at < size; at += RTMP_CHUNK)
	{
		if(at > 0)
		{
			bytes_put(&out, 0xc0 | channel, 1);
			if(extended)
				bytes_put(&out, time, 4);
		}
		bytes_add(&out, message + at, SDL_min(size - at, RTMP_CHUNK));
	}
	bool sent = rtmp_write(rtmp, out.data, out.size);
	bytes_free(&out);
	return sent;
}

/// Sends a message and frees it.
static bool rtmp_say(Rtmp *rtmp, uint8_t channel, uint8_t type, uint32_t stream, Bytes *message)
{
	bool sent = rtmp_send(rtmp, channel, type, 0, stream, message->data, message->size);
	bytes_free(message);
	return sent;
}

// AMF

static void amf_name(Bytes *out, const char *text)
{
	bytes_put(out, (uint32_t)strlen(text), 2);
	bytes_add(out, text, strlen(text));
}

static void amf_text(Bytes *out, const char *text)
{
	bytes_put(out, 2, 1);
	amf_name(out, text);
}

static void amf_number(Bytes *out, double number)
{
	uint64_t bits;
	memcpy(&bits, &number, sizeof(bits));
	bytes_put(out, 0, 1);
	bytes_put(out, (uint32_t)(bits >> 32), 4);
	bytes_put(out, (uint32_t)bits, 4);
}

static void amf_bool(Bytes *out, bool value)
{
	bytes_put(out, 1, 1);
	bytes_put(out, value, 1);
}

static void amf_null(Bytes *out)
{
	bytes_put(out, 5, 1);
}

static void amf_begin(Bytes *out)
{
	bytes_put(out, 3, 1);
}

static void amf_end(Bytes *out)
{
	bytes_put(out, 9, 3);
}

/// One value as it came: a number, or text that points into the message.
typedef struct
{
	int kind;
	double number;
	const uint8_t *text;
	size_t length;
	/// Where an object's names and values are.
	size_t inside;
} AmfValue;

enum
{
	AMF_NUMBER = 0,
	AMF_TEXT = 2,
	AMF_OBJECT = 3,
	AMF_LIST = 8,
};

/// Reads one value and moves `at` past it. False at the end or on anything unknown.
static bool amf_get(const uint8_t *data, size_t size, size_t *at, AmfValue *value, int depth)
{
	if(*at >= size || depth > 8)
		return false;
	*value = (AmfValue){ .kind = data[(*at)++] };
	size_t left = size - *at;
	switch(value->kind)
	{
		case AMF_NUMBER:
		{
			if(left < 8)
				return false;
			uint64_t bits = (uint64_t)bytes_get(data + *at, 4) << 32 | bytes_get(data + *at + 4, 4);
			memcpy(&value->number, &bits, sizeof(bits));
			*at += 8;
			return true;
		}
		case 1:
			*at += 1;
			return left >= 1;
		case AMF_TEXT:
			if(left < 2 || left - 2 < bytes_get(data + *at, 2))
				return false;
			value->length = bytes_get(data + *at, 2);
			value->text = data + *at + 2;
			*at += 2 + value->length;
			return true;
		case AMF_LIST:
			if(left < 4)
				return false;
			*at += 4;
			// fall through
		case AMF_OBJECT:
			value->inside = *at;
			while(*at + 3 <= size)
			{
				size_t length = bytes_get(data + *at, 2);
				if(!length && data[*at + 2] == 9)
				{
					*at += 3;
					return true;
				}
				*at += 2 + length;
				AmfValue item;
				if(!amf_get(data, size, at, &item, depth + 1))
					return false;
			}
			return false;
		default:
			return value->kind == 5 || value->kind == 6;
	}
}

static bool amf_is(const AmfValue *value, const char *text)
{
	return value->kind == AMF_TEXT && value->length == strlen(text) && !memcmp(value->text, text, value->length);
}

/// Finds one of an object's values. The object has been read whole before, so its lengths are good.
static bool amf_find(const uint8_t *data, size_t size, const AmfValue *object, const char *name, AmfValue *value)
{
	size_t at = object->inside;
	if(object->kind != AMF_OBJECT && object->kind != AMF_LIST)
		return false;
	while(at + 3 <= size)
	{
		size_t length = bytes_get(data + at, 2);
		const uint8_t *found = data + at + 2;
		at += 2 + length;
		if(!length || !amf_get(data, size, &at, value, 0))
			return false;
		if(length == strlen(name) && !memcmp(found, name, length))
			return true;
	}
	return false;
}

// What the site says

static void rtmp_take_command(Rtmp *rtmp, const uint8_t *data, size_t size)
{
	size_t at = 0;
	AmfValue name, call, first, second = { .kind = -1 }, detail;
	if(!amf_get(data, size, &at, &name, 0) || !amf_get(data, size, &at, &call, 0) || call.kind != AMF_NUMBER)
		return;
	if(amf_get(data, size, &at, &first, 0) && !amf_get(data, size, &at, &second, 0))
		second.kind = -1;
	int number = (int)call.number;
	if(amf_is(&name, "_result") && number == 1)
		rtmp->connected = true;
	else if(amf_is(&name, "_result") && number == 4 && second.kind == AMF_NUMBER)
		rtmp->stream = (uint32_t)second.number;
	else if(amf_is(&name, "_error") && (number == 1 || number == 4))
		rtmp->refused = true;
	else if(amf_is(&name, "onStatus"))
	{
		if(amf_find(data, size, &second, "code", &detail) && amf_is(&detail, "NetStream.Publish.Start"))
			rtmp->publishing = true;
		else if(amf_find(data, size, &second, "level", &detail) && amf_is(&detail, "error"))
			rtmp->refused = true;
	}
}

static bool rtmp_take_message(Rtmp *rtmp, uint8_t type, const uint8_t *data, size_t size)
{
	if(type == RTMP_SET_CHUNK && size >= 4)
		rtmp->chunk_in = SDL_max(bytes_get(data, 4) & 0x7fffffff, 1);
	else if(type == RTMP_WINDOW && size >= 4)
		rtmp->window = bytes_get(data, 4);
	else if(type == RTMP_CONTROL && size >= 6 && bytes_get(data, 2) == 6)
	{
		Bytes answer = { 0 };
		bytes_put(&answer, 7, 2);
		bytes_add(&answer, data + 2, 4);
		return rtmp_say(rtmp, 2, RTMP_CONTROL, 0, &answer);
	}
	else if(type == RTMP_COMMAND)
		rtmp_take_command(rtmp, data, size);
	return true;
}

static bool rtmp_read_chunk(Rtmp *rtmp)
{
	uint8_t head[11], extended[4];
	if(!rtmp_read(rtmp, head, 1))
		return false;
	int kind = head[0] >> 6, number = head[0] & 0x3f;
	if(number < 2)
		return false;
	RtmpChannel *channel = &rtmp->channels[number];
	static const size_t SIZES[] = { 11, 7, 3, 0 };
	if(SIZES[kind] && !rtmp_read(rtmp, head, SIZES[kind]))
		return false;
	if(kind < 3)
		channel->delta = bytes_get(head, 3);
	if(kind < 2)
	{
		channel->length = bytes_get(head + 3, 3);
		channel->type = head[6];
	}
	if(channel->delta == 0xffffff && !rtmp_read(rtmp, extended, sizeof(extended)))
		return false;
	Bytes *message = &channel->message;
	if(channel->length > RTMP_MOST_MESSAGE || channel->length < message->size)
		return false;
	size_t more = SDL_min(channel->length - message->size, rtmp->chunk_in);
	if(more && !rtmp_read(rtmp, bytes_grow(message, more), more))
		return false;
	if(message->size < channel->length)
		return true;
	bool taken = rtmp_take_message(rtmp, channel->type, message->data, message->size);
	bytes_free(message);
	if(!taken)
		return false;
	if(rtmp->window && rtmp->received - rtmp->acknowledged >= rtmp->window / 2)
	{
		rtmp->acknowledged = rtmp->received;
		Bytes count = { 0 };
		bytes_put(&count, rtmp->received, 4);
		return rtmp_say(rtmp, 2, RTMP_ACKNOWLEDGE, 0, &count);
	}
	return true;
}

/// Handles whatever the site has sent so far. False when it hung up or refused the stream.
static bool rtmp_listen(Rtmp *rtmp)
{
	while(!rtmp->refused)
	{
		struct pollfd wait = { .fd = rtmp->fd, .events = POLLIN };
		if(!(rtmp->ssl && SSL_pending(rtmp->ssl)) && rtmp_poll(&wait, 1, 0) <= 0)
			return true;
		// TLS 1.3 sends tickets that carry nothing to read, so look before reading for real.
		if(rtmp->ssl)
		{
			uint8_t peek;
			ERR_clear_error();
			SSL_clear_mode(rtmp->ssl, SSL_MODE_AUTO_RETRY);
			int got = SSL_peek(rtmp->ssl, &peek, 1);
			SSL_set_mode(rtmp->ssl, SSL_MODE_AUTO_RETRY);
			if(got <= 0 && SSL_get_error(rtmp->ssl, got) == SSL_ERROR_WANT_READ)
				continue;
			if(got <= 0)
				return false;
		}
		if(!rtmp_read_chunk(rtmp))
			return false;
	}
	return false;
}

// Connecting

static void rtmp_set_waiting(RtmpSocket fd, bool waits)
{
#ifdef _WIN32
	u_long never = !waits;
	ioctlsocket(fd, FIONBIO, &never);
#else
	int flags = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, waits ? flags & ~O_NONBLOCK : flags | O_NONBLOCK);
#endif
}

/// Connects without waiting longer than the timeout, which the system would.
static bool rtmp_reach(RtmpSocket fd, const struct sockaddr *address, socklen_t size)
{
	rtmp_set_waiting(fd, false);
	bool reached = connect(fd, address, size) == 0;
	if(!reached)
	{
		struct pollfd wait = { .fd = fd, .events = POLLOUT };
		int error = 0;
		socklen_t length = sizeof(error);
		reached = rtmp_poll(&wait, 1, RTMP_TIMEOUT_S * 1000) > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&error, &length) == 0 && !error;
	}
	rtmp_set_waiting(fd, true);
	return reached;
}

static bool rtmp_dial(Rtmp *rtmp, const char *host, const char *port)
{
	struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *found = NULL;
	if(getaddrinfo(host, port, &hints, &found) != 0)
		return false;
	for(struct addrinfo *address = found; address && rtmp->fd == RTMP_NO_SOCKET; address = address->ai_next)
	{
		RtmpSocket fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
		if(fd == RTMP_NO_SOCKET)
			continue;
		int on = 1, held = 128 << 10;
#ifdef _WIN32
		DWORD limit = RTMP_TIMEOUT_S * 1000;
#else
		struct timeval limit = { .tv_sec = RTMP_TIMEOUT_S };
#endif
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof(on));
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&limit, sizeof(limit));
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&limit, sizeof(limit));
		// Little is held here, so a slow connection shows up in our own queue at once.
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, (const char *)&held, sizeof(held));
		if(rtmp_reach(fd, address->ai_addr, (socklen_t)address->ai_addrlen))
			rtmp->fd = fd;
		else
			rtmp_close_socket(fd);
	}
	freeaddrinfo(found);
	return rtmp->fd != RTMP_NO_SOCKET;
}

#ifdef _WIN32
/// Asks Windows whether the site's certificate is good. It fetches authorities it has not used before.
static int rtmp_verify(X509_STORE_CTX *store, void *user)
{
	SSL *ssl = X509_STORE_CTX_get_ex_data(store, SSL_get_ex_data_X509_STORE_CTX_idx());
	const char *host = ssl ? SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name) : NULL;
	STACK_OF(X509) *sent = X509_STORE_CTX_get0_untrusted(store);
	HCERTSTORE kept = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, NULL);
	PCCERT_CONTEXT own = NULL;
	PCCERT_CHAIN_CONTEXT chain = NULL;
	wchar_t name[256];
	bool good = false;
	for(int i = -1; kept && i < sk_X509_num(sent); i++)
	{
		unsigned char *encoded = NULL;
		int size = i2d_X509(i < 0 ? X509_STORE_CTX_get0_cert(store) : sk_X509_value(sent, i), &encoded);
		if(size > 0)
			CertAddEncodedCertificateToStore(kept, X509_ASN_ENCODING, encoded, (DWORD)size, CERT_STORE_ADD_ALWAYS, i < 0 ? &own : NULL);
		OPENSSL_free(encoded);
	}
	CERT_CHAIN_PARA about = { .cbSize = sizeof(about) };
	if(own && host && MultiByteToWideChar(CP_UTF8, 0, host, -1, name, (int)SDL_arraysize(name)) && CertGetCertificateChain(NULL, own, NULL, kept, &about, 0, NULL, &chain))
	{
		SSL_EXTRA_CERT_CHAIN_POLICY_PARA site = { .dwAuthType = AUTHTYPE_SERVER, .pwszServerName = name };
		site.cbSize = sizeof(site);
		CERT_CHAIN_POLICY_PARA policy = { .cbSize = sizeof(policy), .pvExtraPolicyPara = &site };
		CERT_CHAIN_POLICY_STATUS status = { .cbSize = sizeof(status) };
		good = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &policy, &status) && !status.dwError;
	}
	if(chain)
		CertFreeCertificateChain(chain);
	if(own)
		CertFreeCertificateContext(own);
	if(kept)
		CertCloseStore(kept, 0);
	X509_STORE_CTX_set_error(store, good ? X509_V_OK : X509_V_ERR_CERT_UNTRUSTED);
	return good;
}

/// Windows checks the name along with the certificate.
static bool rtmp_expect(SSL *ssl, const char *host)
{
	return true;
}
#else
static bool rtmp_expect(SSL *ssl, const char *host)
{
	return SSL_set1_host(ssl, host) == 1;
}
#endif

static bool rtmp_encrypt(Rtmp *rtmp, const char *host)
{
	rtmp->context = SSL_CTX_new(TLS_client_method());
	if(!rtmp->context)
		return false;
#ifdef _WIN32
	SSL_CTX_set_cert_verify_callback(rtmp->context, rtmp_verify, NULL);
#else
	if(SSL_CTX_load_verify_locations(rtmp->context, getenv("SSL_CERT_FILE"), NULL) != 1)
		return false;
#endif
	SSL_CTX_set_min_proto_version(rtmp->context, TLS1_2_VERSION);
	SSL_CTX_set_verify(rtmp->context, SSL_VERIFY_PEER, NULL);
	rtmp->ssl = SSL_new(rtmp->context);
	return rtmp->ssl
		&& SSL_set_tlsext_host_name(rtmp->ssl, host) == 1
		&& rtmp_expect(rtmp->ssl, host)
		&& SSL_set_fd(rtmp->ssl, (int)rtmp->fd) == 1
		&& SSL_connect(rtmp->ssl) == 1;
}

static bool rtmp_greet(Rtmp *rtmp)
{
	uint8_t ours[1 + RTMP_HANDSHAKE] = { 3 }, theirs[1 + RTMP_HANDSHAKE], echo[RTMP_HANDSHAKE];
	RAND_bytes(ours + 9, RTMP_HANDSHAKE - 8);
	return rtmp_write(rtmp, ours, sizeof(ours))
		&& rtmp_read(rtmp, theirs, sizeof(theirs)) && theirs[0] == 3
		&& rtmp_write(rtmp, theirs + 1, RTMP_HANDSHAKE)
		&& rtmp_read(rtmp, echo, sizeof(echo));
}

static bool rtmp_wait(Rtmp *rtmp, const bool *done)
{
	while(!*done && !rtmp->refused)
	{
		if(!rtmp_read_chunk(rtmp))
			return false;
	}
	return *done;
}

/// Calls something on the site that takes the stream's key.
static bool rtmp_call(Rtmp *rtmp, const char *name, int number, const char *key)
{
	Bytes call = { 0 };
	amf_text(&call, name);
	amf_number(&call, number);
	amf_null(&call);
	if(key)
		amf_text(&call, key);
	return rtmp_say(rtmp, 3, RTMP_COMMAND, 0, &call);
}

static RtmpResult rtmp_introduce(Rtmp *rtmp, const char *url, const char *app, const char *key)
{
	Bytes chunk = { 0 }, about = { 0 }, publish = { 0 };
	bytes_put(&chunk, RTMP_CHUNK, 4);
	amf_text(&about, "connect");
	amf_number(&about, 1);
	amf_begin(&about);
	amf_name(&about, "app");
	amf_text(&about, app);
	amf_name(&about, "type");
	amf_text(&about, "nonprivate");
	amf_name(&about, "flashVer");
	amf_text(&about, "FMLE/3.0 (compatible; Another)");
	amf_name(&about, "tcUrl");
	amf_text(&about, url);
	amf_end(&about);
	bool said = rtmp_say(rtmp, 2, RTMP_SET_CHUNK, 0, &chunk);
	if(!rtmp_say(rtmp, 3, RTMP_COMMAND, 0, &about) || !said)
		return RTMP_UNREACHABLE;
	if(!rtmp_wait(rtmp, &rtmp->connected))
		return rtmp->refused ? RTMP_REFUSED : RTMP_UNREACHABLE;

	bool asked = rtmp_call(rtmp, "releaseStream", 2, key) && rtmp_call(rtmp, "FCPublish", 3, key) && rtmp_call(rtmp, "createStream", 4, NULL);
	while(asked && !rtmp->stream && !rtmp->refused)
		asked = rtmp_read_chunk(rtmp);
	// Sites hang up without a word when they do not know the key.
	if(!rtmp->stream)
		return RTMP_REFUSED;
	amf_text(&publish, "publish");
	amf_number(&publish, 5);
	amf_null(&publish);
	amf_text(&publish, key);
	amf_text(&publish, "live");
	return rtmp_say(rtmp, 3, RTMP_COMMAND, rtmp->stream, &publish) && rtmp_wait(rtmp, &rtmp->publishing) ? RTMP_READY : RTMP_REFUSED;
}

/// Connects to `url`, like rtmps://host:443/app, and starts a stream with `key`.
static RtmpResult rtmp_open(Rtmp *rtmp, const char *url, const char *key)
{
	*rtmp = (Rtmp){ .fd = RTMP_NO_SOCKET, .chunk_in = 128 };
	CURLU *parts = curl_url();
	char *scheme = NULL, *host = NULL, *port = NULL, *path = NULL, *query = NULL, *app = NULL;
	RtmpResult result = RTMP_UNREACHABLE;
	if(parts && curl_url_set(parts, CURLUPART_URL, url, CURLU_NON_SUPPORT_SCHEME) == CURLUE_OK
		&& curl_url_get(parts, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK && curl_url_get(parts, CURLUPART_HOST, &host, 0) == CURLUE_OK)
	{
		bool encrypted = !strcmp(scheme, "rtmps");
		curl_url_get(parts, CURLUPART_PORT, &port, 0);
		curl_url_get(parts, CURLUPART_PATH, &path, 0);
		curl_url_get(parts, CURLUPART_QUERY, &query, 0);
		SDL_asprintf(&app, "%s%s%s", path && *path ? path + 1 : "", query ? "?" : "", query ? query : "");
		if(app && rtmp_dial(rtmp, host, port ? port : encrypted ? "443" : "1935") && (!encrypted || rtmp_encrypt(rtmp, host)) && rtmp_greet(rtmp))
			result = rtmp_introduce(rtmp, url, app, key);
	}
	SDL_free(app);
	curl_free(query);
	curl_free(path);
	curl_free(port);
	curl_free(host);
	curl_free(scheme);
	curl_url_cleanup(parts);
	return result;
}

static void rtmp_finish(Rtmp *rtmp, const char *key)
{
	if(rtmp->publishing)
	{
		rtmp_call(rtmp, "FCUnpublish", 6, key);
		Bytes end = { 0 };
		amf_text(&end, "deleteStream");
		amf_number(&end, 7);
		amf_null(&end);
		amf_number(&end, rtmp->stream);
		rtmp_say(rtmp, 3, RTMP_COMMAND, 0, &end);
	}
	if(rtmp->ssl)
		SSL_shutdown(rtmp->ssl);
	rtmp_close(rtmp);
}
