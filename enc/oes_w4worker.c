/* SPDX-License-Identifier: GPL-2.0 */
/*
 * oes-w4worker - Wave420L HEVC 编码 worker（独立进程）
 *
 * 由 oes_w4proc.c 在每次 HEVC 会话时 fork+exec 起来，通过 stdin/stdout
 * 收发帧与码流。会话结束（收到 CMD_EXIT 或父进程消失）立即退出，
 * 让内核把 /dev/HevcEnc、dma 缓冲、编码器状态彻底回收。
 *
 * 这条路径刻意与 w4test 保持一致 —— 它是唯一从未把整机带崩的方式。
 *
 * 协议（全部主机字节序）：
 *   请求 struct w4p_hdr { cmd, len, fmt, idr, ys, us, qp } + len 字节负载
 *     cmd = 0 退出 / 1 编码 / 2 设 QP
 *     负载 = y 平面 (ys × h) 紧跟 uv 平面 (us × h/2)
 *   应答 struct w4p_rep { status, len, key } + len 字节 Annex-B 码流
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "oes_w4enc.h"

struct w4p_hdr {
	uint32_t cmd;
	uint32_t len;
	uint32_t fmt;
	uint32_t idr;
	uint32_t ys;
	uint32_t us;
	uint32_t qp;
};

struct w4p_rep {
	int32_t  status;
	uint32_t len;
	uint32_t key;
};

#define CMD_EXIT	0u
#define CMD_ENC		1u
#define CMD_QP		2u

static int read_full(int fd, void *buf, size_t n)
{
	unsigned char *p = buf;

	while (n) {
		ssize_t k = read(fd, p, n);

		if (k > 0) {
			p += k;
			n -= (size_t)k;
		} else if (k == 0) {
			return -1;
		} else if (errno != EINTR) {
			return -1;
		}
	}
	return 0;
}

static int write_full(int fd, const void *buf, size_t n)
{
	const unsigned char *p = buf;

	while (n) {
		ssize_t k = write(fd, p, n);

		if (k > 0) {
			p += k;
			n -= (size_t)k;
		} else if (k < 0 && errno != EINTR) {
			return -1;
		}
	}
	return 0;
}

static int reply(int32_t status, uint32_t len, uint32_t key, const void *data)
{
	struct w4p_rep r = { status, len, key };

	if (write_full(1, &r, sizeof(r)) < 0)
		return -1;
	if (len && write_full(1, data, len) < 0)
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	struct oes_w4enc *e = NULL;
	unsigned char *inbuf = NULL, *outbuf = NULL;
	size_t in_cap = 0;
	size_t out_cap;
	int w, h, fps, gop, bitrate, qp;
	int ret;

	if (argc < 7) {
		fprintf(stderr, "usage: %s w h fps gop bitrate qp\n", argv[0]);
		return 2;
	}
	w	= atoi(argv[1]);
	h	= atoi(argv[2]);
	fps	= atoi(argv[3]);
	gop	= atoi(argv[4]);
	bitrate	= atoi(argv[5]);
	qp	= atoi(argv[6]);

	ret = oes_w4enc_open(&e, w, h, fps, gop, bitrate, qp);
	if (ret < 0) {
		reply(ret, 0, 0, NULL);
		return 1;
	}

	out_cap = (size_t)w * (size_t)h / 2 + 4 * 1024 * 1024;
	outbuf = malloc(out_cap);
	if (!outbuf) {
		reply(-ENOMEM, 0, 0, NULL);
		oes_w4enc_close(e);
		return 1;
	}

	if (reply(0, 0, 0, NULL) < 0)
		goto done;

	for (;;) {
		struct w4p_hdr hd;

		if (read_full(0, &hd, sizeof(hd)) < 0)
			break;
		if (hd.cmd == CMD_EXIT)
			break;

		if (hd.cmd == CMD_QP) {
			oes_w4enc_set_qp(e, (int)hd.qp);
			if (reply(0, 0, 0, NULL) < 0)
				break;
			continue;
		}
		if (hd.cmd != CMD_ENC || hd.len == 0)
			continue;

		if (hd.len > in_cap) {
			unsigned char *nb = realloc(inbuf, hd.len);

			if (!nb) {
				reply(-ENOMEM, 0, 0, NULL);
				continue;
			}
			inbuf = nb;
			in_cap = hd.len;
		}
		if (read_full(0, inbuf, hd.len) < 0)
			break;

		{
			const uint8_t *y  = inbuf;
			const uint8_t *uv = inbuf + (size_t)hd.ys * (size_t)h;
			int key = 0;
			int n;

			n = oes_w4enc_encode(e, y, (int)hd.ys, uv, (int)hd.us,
					     (int)hd.fmt, (int)hd.idr, outbuf,
					     out_cap, &key);
			if (n < 0) {
				if (reply(n, 0, 0, NULL) < 0)
					break;
				continue;
			}
			if (reply(0, (uint32_t)n, (uint32_t)key, outbuf) < 0)
				break;
		}
	}

done:
	oes_w4enc_close(e);
	free(inbuf);
	free(outbuf);
	return 0;
}
