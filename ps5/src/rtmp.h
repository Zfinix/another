// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL
//
// Sends video to a live streaming site over RTMP, encrypted when the address says rtmps. Every call
// blocks, so it belongs on a thread of its own.

#pragma once

#import <Foundation/Foundation.h>

#include <netdb.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <unistd.h>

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

typedef struct
{
	uint32_t length;
	uint8_t type;
	uint32_t delta;
	__strong NSMutableData *message;
} RtmpChannel;

typedef struct
{
	int fd;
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
	if(rtmp->ssl)
		SSL_free(rtmp->ssl);
	if(rtmp->context)
		SSL_CTX_free(rtmp->context);
	if(rtmp->fd >= 0)
		close(rtmp->fd);
	for(int i = 0; i < RTMP_MOST_CHANNELS; i++)
		rtmp->channels[i].message = nil;
	rtmp->ssl = NULL;
	rtmp->context = NULL;
	rtmp->fd = -1;
}

static bool rtmp_write(Rtmp *rtmp, const void *data, size_t size)
{
	const uint8_t *at = data;
	while(size > 0)
	{
		ssize_t written = rtmp->ssl ? SSL_write(rtmp->ssl, at, (int)MIN(size, INT_MAX)) : send(rtmp->fd, at, size, 0);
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
		ssize_t got = rtmp->ssl ? SSL_read(rtmp->ssl, at, (int)MIN(size, INT_MAX)) : recv(rtmp->fd, at, size, 0);
		if(got < 0 && !rtmp->ssl && errno == EINTR)
			continue;
		if(got <= 0)
			return false;
		at += got;
		size -= (size_t)got;
	}
	return true;
}

static void rtmp_put(NSMutableData *data, uint32_t value, int bytes)
{
	uint32_t big = CFSwapInt32HostToBig(value);
	[data appendBytes:(uint8_t *)&big + 4 - bytes length:(NSUInteger)bytes];
}

static uint32_t rtmp_get(const uint8_t *data, int bytes)
{
	uint32_t value = 0;
	for(int i = 0; i < bytes; i++)
		value = value << 8 | data[i];
	return value;
}

static bool rtmp_send(Rtmp *rtmp, uint8_t channel, uint8_t type, uint32_t time, uint32_t stream, NSData *message)
{
	bool extended = time >= 0xffffff;
	NSMutableData *out = [NSMutableData dataWithCapacity:message.length + 64];
	rtmp_put(out, channel, 1);
	rtmp_put(out, extended ? 0xffffff : time, 3);
	rtmp_put(out, (uint32_t)message.length, 3);
	rtmp_put(out, type, 1);
	uint32_t little = CFSwapInt32HostToLittle(stream);
	[out appendBytes:&little length:sizeof(little)];
	if(extended)
		rtmp_put(out, time, 4);
	for(NSUInteger at = 0; at < message.length; at += RTMP_CHUNK)
	{
		if(at > 0)
		{
			rtmp_put(out, 0xc0 | channel, 1);
			if(extended)
				rtmp_put(out, time, 4);
		}
		[out appendBytes:(const uint8_t *)message.bytes + at length:MIN(message.length - at, RTMP_CHUNK)];
	}
	return rtmp_write(rtmp, out.bytes, out.length);
}

#pragma mark - AMF

static void amf_text(NSMutableData *data, NSString *text)
{
	NSData *bytes = [text dataUsingEncoding:NSUTF8StringEncoding];
	rtmp_put(data, (uint32_t)bytes.length, 2);
	[data appendData:bytes];
}

/// Writes text, numbers, booleans, objects and null.
static void amf_put(NSMutableData *data, id value)
{
	if([value isKindOfClass:NSString.class])
	{
		rtmp_put(data, 2, 1);
		amf_text(data, value);
	}
	else if([value isKindOfClass:NSNumber.class] && CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID())
	{
		rtmp_put(data, 1, 1);
		rtmp_put(data, [value boolValue], 1);
	}
	else if([value isKindOfClass:NSNumber.class])
	{
		rtmp_put(data, 0, 1);
		CFSwappedFloat64 number = CFConvertDoubleHostToSwapped([value doubleValue]);
		[data appendBytes:&number length:sizeof(number)];
	}
	else if([value isKindOfClass:NSDictionary.class])
	{
		rtmp_put(data, 3, 1);
		for(NSString *key in value)
		{
			amf_text(data, key);
			amf_put(data, value[key]);
		}
		rtmp_put(data, 9, 3);
	}
	else
		rtmp_put(data, 5, 1);
}

static NSData *amf(NSArray *values)
{
	NSMutableData *data = [NSMutableData data];
	for(id value in values)
		amf_put(data, value);
	return data;
}

/// Reads one value and moves `at` past it. Returns nil at the end or on anything unknown.
static id amf_get(const uint8_t *data, size_t size, size_t *at)
{
	if(*at >= size)
		return nil;
	uint8_t kind = data[(*at)++];
	size_t left = size - *at;
	if(kind == 0 && left >= 8)
	{
		CFSwappedFloat64 number;
		memcpy(&number, data + *at, sizeof(number));
		*at += 8;
		return @(CFConvertDoubleSwappedToHost(number));
	}
	if(kind == 1 && left >= 1)
		return @(data[(*at)++] != 0);
	if(kind == 2 && left >= 2)
	{
		size_t length = rtmp_get(data + *at, 2);
		if(left < 2 + length)
			return nil;
		NSString *text = [[NSString alloc] initWithBytes:data + *at + 2 length:length encoding:NSUTF8StringEncoding];
		*at += 2 + length;
		return text ?: @"";
	}
	if(kind == 3 || (kind == 8 && left >= 4))
	{
		if(kind == 8)
			*at += 4;
		NSMutableDictionary *object = [NSMutableDictionary dictionary];
		while(*at + 3 <= size)
		{
			size_t length = rtmp_get(data + *at, 2);
			if(length == 0 && data[*at + 2] == 9)
			{
				*at += 3;
				return object;
			}
			if(*at + 2 + length > size)
				return nil;
			NSString *key = [[NSString alloc] initWithBytes:data + *at + 2 length:length encoding:NSUTF8StringEncoding];
			*at += 2 + length;
			id value = amf_get(data, size, at);
			if(!value || !key)
				return nil;
			object[key] = value;
		}
		return nil;
	}
	return kind == 5 || kind == 6 ? NSNull.null : nil;
}

#pragma mark - What the site says

static void rtmp_take_command(Rtmp *rtmp, NSData *message)
{
	size_t at = 0;
	NSString *name = amf_get(message.bytes, message.length, &at);
	NSNumber *call = amf_get(message.bytes, message.length, &at);
	id first = amf_get(message.bytes, message.length, &at);
	id second = first ? amf_get(message.bytes, message.length, &at) : nil;
	if(![name isKindOfClass:NSString.class] || ![call isKindOfClass:NSNumber.class])
		return;
	if([name isEqualToString:@"_result"] && call.intValue == 1)
		rtmp->connected = true;
	else if([name isEqualToString:@"_result"] && call.intValue == 4 && [second isKindOfClass:NSNumber.class])
		rtmp->stream = [second unsignedIntValue];
	else if([name isEqualToString:@"_error"] && (call.intValue == 1 || call.intValue == 4))
		rtmp->refused = true;
	else if([name isEqualToString:@"onStatus"] && [second isKindOfClass:NSDictionary.class])
	{
		if([second[@"code"] isEqual:@"NetStream.Publish.Start"])
			rtmp->publishing = true;
		else if([second[@"level"] isEqual:@"error"])
			rtmp->refused = true;
	}
}

static bool rtmp_take_message(Rtmp *rtmp, uint8_t type, NSData *message)
{
	const uint8_t *data = message.bytes;
	if(type == RTMP_SET_CHUNK && message.length >= 4)
		rtmp->chunk_in = MAX(rtmp_get(data, 4) & 0x7fffffff, 1);
	else if(type == RTMP_WINDOW && message.length >= 4)
		rtmp->window = rtmp_get(data, 4);
	else if(type == RTMP_CONTROL && message.length >= 6 && rtmp_get(data, 2) == 6)
	{
		NSMutableData *answer = [NSMutableData data];
		rtmp_put(answer, 7, 2);
		[answer appendBytes:data + 2 length:4];
		return rtmp_send(rtmp, 2, RTMP_CONTROL, 0, 0, answer);
	}
	else if(type == RTMP_COMMAND)
		rtmp_take_command(rtmp, message);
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
		channel->delta = rtmp_get(head, 3);
	if(kind < 2)
	{
		channel->length = rtmp_get(head + 3, 3);
		channel->type = head[6];
	}
	if(channel->delta == 0xffffff && !rtmp_read(rtmp, extended, sizeof(extended)))
		return false;
	if(channel->length > RTMP_MOST_MESSAGE)
		return false;
	if(!channel->message)
		channel->message = [NSMutableData data];
	NSUInteger had = channel->message.length, more = MIN(channel->length - had, rtmp->chunk_in);
	channel->message.length = had + more;
	if(more && !rtmp_read(rtmp, (uint8_t *)channel->message.mutableBytes + had, more))
		return false;
	if(channel->message.length < channel->length)
		return true;
	NSData *message = channel->message;
	channel->message = nil;
	if(!rtmp_take_message(rtmp, channel->type, message))
		return false;
	if(rtmp->window && rtmp->received - rtmp->acknowledged >= rtmp->window / 2)
	{
		rtmp->acknowledged = rtmp->received;
		NSMutableData *count = [NSMutableData data];
		rtmp_put(count, rtmp->received, 4);
		return rtmp_send(rtmp, 2, RTMP_ACKNOWLEDGE, 0, 0, count);
	}
	return true;
}

/// Handles whatever the site has sent so far. False when it hung up or refused the stream.
static bool rtmp_listen(Rtmp *rtmp)
{
	while(!rtmp->refused)
	{
		struct pollfd wait = { .fd = rtmp->fd, .events = POLLIN };
		if(!(rtmp->ssl && SSL_pending(rtmp->ssl)) && poll(&wait, 1, 0) <= 0)
			return true;
		// TLS 1.3 sends tickets that carry nothing to read, so look before reading for real.
		if(rtmp->ssl)
		{
			uint8_t peek;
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

#pragma mark - Connecting

static bool rtmp_dial(Rtmp *rtmp, NSString *host, NSString *port)
{
	struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *found = NULL;
	if(getaddrinfo(host.UTF8String, port.UTF8String, &hints, &found) != 0)
		return false;
	for(struct addrinfo *address = found; address && rtmp->fd < 0; address = address->ai_next)
	{
		int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
		if(fd < 0)
			continue;
		int on = 1, timeout = RTMP_TIMEOUT_S, held = 256 << 10;
		struct timeval limit = { .tv_sec = RTMP_TIMEOUT_S };
		setsockopt(fd, IPPROTO_TCP, TCP_CONNECTIONTIMEOUT, &timeout, sizeof(timeout));
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
		setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
		// Little is held here, so a slow connection shows up in our own queue at once.
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &held, sizeof(held));
		if(connect(fd, address->ai_addr, address->ai_addrlen) == 0)
			rtmp->fd = fd;
		else
			close(fd);
	}
	freeaddrinfo(found);
	return rtmp->fd >= 0;
}

static bool rtmp_encrypt(Rtmp *rtmp, NSString *host, const char *authorities)
{
	rtmp->context = SSL_CTX_new(TLS_client_method());
	if(!rtmp->context || SSL_CTX_load_verify_locations(rtmp->context, authorities, NULL) != 1)
		return false;
	SSL_CTX_set_min_proto_version(rtmp->context, TLS1_2_VERSION);
	SSL_CTX_set_verify(rtmp->context, SSL_VERIFY_PEER, NULL);
	rtmp->ssl = SSL_new(rtmp->context);
	return rtmp->ssl
		&& SSL_set_tlsext_host_name(rtmp->ssl, host.UTF8String) == 1
		&& SSL_set1_host(rtmp->ssl, host.UTF8String) == 1
		&& SSL_set_fd(rtmp->ssl, rtmp->fd) == 1
		&& SSL_connect(rtmp->ssl) == 1;
}

static bool rtmp_greet(Rtmp *rtmp)
{
	uint8_t ours[1 + RTMP_HANDSHAKE] = { 3 }, theirs[1 + RTMP_HANDSHAKE], echo[RTMP_HANDSHAKE];
	arc4random_buf(ours + 9, RTMP_HANDSHAKE - 8);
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

/// Connects to `url`, like rtmps://host:443/app, and starts a stream with `key`.
static RtmpResult rtmp_open(Rtmp *rtmp, NSString *url, NSString *key, const char *authorities)
{
	*rtmp = (Rtmp){ .fd = -1, .chunk_in = 128 };
	NSURLComponents *parts = [NSURLComponents componentsWithString:url];
	bool encrypted = [parts.scheme isEqualToString:@"rtmps"];
	NSString *host = parts.host, *app = parts.path.length > 1 ? [parts.path substringFromIndex:1] : @"";
	if(parts.query)
		app = [app stringByAppendingFormat:@"?%@", parts.query];
	NSString *port = (parts.port ?: (encrypted ? @443 : @1935)).stringValue;
	if(!host || !rtmp_dial(rtmp, host, port) || (encrypted && !rtmp_encrypt(rtmp, host, authorities)) || !rtmp_greet(rtmp))
		return RTMP_UNREACHABLE;

	NSMutableData *chunk = [NSMutableData data];
	rtmp_put(chunk, RTMP_CHUNK, 4);
	NSDictionary *about = @{ @"app" : app, @"type" : @"nonprivate", @"flashVer" : @"FMLE/3.0 (compatible; Another)", @"tcUrl" : url };
	if(!rtmp_send(rtmp, 2, RTMP_SET_CHUNK, 0, 0, chunk) || !rtmp_send(rtmp, 3, RTMP_COMMAND, 0, 0, amf(@[ @"connect", @1, about ])))
		return RTMP_UNREACHABLE;
	if(!rtmp_wait(rtmp, &rtmp->connected))
		return rtmp->refused ? RTMP_REFUSED : RTMP_UNREACHABLE;

	bool asked = rtmp_send(rtmp, 3, RTMP_COMMAND, 0, 0, amf(@[ @"releaseStream", @2, NSNull.null, key ]))
		&& rtmp_send(rtmp, 3, RTMP_COMMAND, 0, 0, amf(@[ @"FCPublish", @3, NSNull.null, key ]))
		&& rtmp_send(rtmp, 3, RTMP_COMMAND, 0, 0, amf(@[ @"createStream", @4, NSNull.null ]));
	while(asked && !rtmp->stream && !rtmp->refused)
		asked = rtmp_read_chunk(rtmp);
	// Sites hang up without a word when they do not know the key.
	if(!rtmp->stream || !rtmp_send(rtmp, 3, RTMP_COMMAND, 0, rtmp->stream, amf(@[ @"publish", @5, NSNull.null, key, @"live" ])) || !rtmp_wait(rtmp, &rtmp->publishing))
		return RTMP_REFUSED;
	return RTMP_READY;
}

static void rtmp_finish(Rtmp *rtmp, NSString *key)
{
	if(rtmp->publishing)
	{
		rtmp_send(rtmp, 3, RTMP_COMMAND, 0, 0, amf(@[ @"FCUnpublish", @6, NSNull.null, key ]));
		rtmp_send(rtmp, 3, RTMP_COMMAND, 0, 0, amf(@[ @"deleteStream", @7, NSNull.null, @(rtmp->stream) ]));
	}
	if(rtmp->ssl)
		SSL_shutdown(rtmp->ssl);
	rtmp_close(rtmp);
}
