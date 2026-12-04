/* SPDX-License-Identifier: GPL-2.0 */
/*
 * oes_w4proc.c - Wave420L HEVC 编码的「进程隔离代理」
 *
 * 【为什么要有这个文件】
 *   把 /dev/HevcEnc 的编码会话放在守护进程里长期复用，实测 6 次把整机挂死，
 *   且内核日志/pstore 全无、编码器异常后无法软复位（rmmod 也挂），只能断电。
 *   唯一从未出过问题的是 w4test —— 独立进程、开会话、编完退出。
 *
 *   所以这里实现与 oes_w4enc.h **完全同名的 API**，但内部 fork+exec
 *   `oes-w4worker`：
 *     - 守护进程不再链接 vpuapi/vdi，地址空间里没有任何 Wave420L 代码；
 *     - 一个会话 = 一个 worker 进程；会话结束 worker 退出，
 *       fd / 映射 / 设备状态由内核彻底回收（等价 w4test 的收尾路径）；
 *     - worker 死掉只会让本次会话失败，不会把状态留给下一个会话。
 *
 * 【开关】/usr/local/oes-hwaccel/hevc-off 存在时直接拒绝（无需重启任何服务）。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "oes_w4enc.h"

#define W4P_WORKER	"/usr/local/oes-hwaccel/oes-w4worker"
#define W4P_OFF_FLAG	"/usr/local/oes-hwaccel/hevc-off"
#define W4P_CMD_EXIT	0u
#define W4P_CMD_ENC	1u
#define W4P_CMD_QP	2u
#define W4P_TIMEOUT_MS	15000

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

struct oes_w4enc {
	pid_t		pid;
	int		in_fd;
	int		out_fd;
	int		w, h;
	unsigned char  *scratch;
	size_t		scratch_cap;
	unsigned long	frames;
	unsigned long	errors;
	int		dead;
};

static void w4p_log(const char *fmt, ...)
{
	va_list ap;
	FILE *f = fopen("/vol1/oes-hwaccel-data/w4proc.log", "a");

	if (!f)
		return;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fclose(f);
}

/* 带超时的全量写；返回 0 成功 */
static int write_full(int fd, const void *buf, size_t n, int timeout_ms)
{
	const unsigned char *p = buf;
	struct pollfd pfd = { .fd = fd, .events = POLLOUT };

	while (n) {
		ssize_t k = write(fd, p, n);

		if (k > 0) {
			p += k;
			n -= (size_t)k;
			continue;
		}
		if (k < 0 && (errno == EINTR))
			continue;
		if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (poll(&pfd, 1, timeout_ms) <= 0)
				return -ETIMEDOUT;
			continue;
		}
		return -EPIPE;
	}
	return 0;
}

static int read_full(int fd, void *buf, size_t n, int timeout_ms)
{
	unsigned char *p = buf;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	while (n) {
		ssize_t k = read(fd, p, n);

		if (k > 0) {
			p += k;
			n -= (size_t)k;
			continue;
		}
		if (k == 0)
			return -EPIPE;
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			if (poll(&pfd, 1, timeout_ms) <= 0)
				return -ETIMEDOUT;
			continue;
		}
		return -EIO;
	}
	return 0;
}

/* 子进程里：除了 0/1/2 之外全部关掉，保证和 w4test 一样是"干净进程" */
static void child_close_all(void)
{
	int fd;

	for (fd = 3; fd < 1024; fd++)
		close(fd);
}

int oes_w4enc_open(struct oes_w4enc **out, int w, int h, int fps, int gop,
		   int bitrate, int qp)
{
	struct oes_w4enc *e;
	int pin[2], pout[2];
	char a[6][16];
	const char *worker = W4P_WORKER;

	if (!out)
		return -EINVAL;
	*out = NULL;

	/* 封存开关：文件存在即拒绝，不碰任何硬件 */
	if (access(W4P_OFF_FLAG, F_OK) == 0) {
		w4p_log("HEVC 已封存（%s 存在），拒绝创建会话", W4P_OFF_FLAG);
		return -ENODEV;
	}

	e = calloc(1, sizeof(*e));
	if (!e)
		return -ENOMEM;
	e->w = w;
	e->h = h;
	e->in_fd = e->out_fd = -1;

	if (pipe(pin) < 0 || pipe(pout) < 0) {
		free(e);
		return -errno;
	}

	e->pid = fork();
	if (e->pid < 0) {
		close(pin[0]); close(pin[1]);
		close(pout[0]); close(pout[1]);
		free(e);
		return -errno;
	}

	if (e->pid == 0) {
		/* --- worker --- */
		snprintf(a[0], sizeof(a[0]), "%d", w);
		snprintf(a[1], sizeof(a[1]), "%d", h);
		snprintf(a[2], sizeof(a[2]), "%d", fps);
		snprintf(a[3], sizeof(a[3]), "%d", gop);
		snprintf(a[4], sizeof(a[4]), "%d", bitrate);
		snprintf(a[5], sizeof(a[5]), "%d", qp);
		dup2(pin[0], 0);
		dup2(pout[1], 1);
		child_close_all();
		execl(worker, "oes-w4worker", a[0], a[1], a[2], a[3], a[4], a[5],
		      (char *)NULL);
		_exit(127);
	}

	close(pin[0]);
	close(pout[1]);
	e->in_fd = pin[1];
	e->out_fd = pout[0];

	/* 握手：worker 先回一个 status，确认固件/设备都起来了 */
	{
		struct w4p_rep r;

		if (read_full(e->out_fd, &r, sizeof(r), 8000) < 0 || r.status != 0) {
			w4p_log("worker 启动失败 w=%d h=%d status=%d", w, h,
				(int)r.status);
			oes_w4enc_close(e);
			return -EIO;
		}
	}

	w4p_log("worker 就绪 pid=%d %dx%d fps=%d gop=%d br=%d qp=%d",
		(int)e->pid, w, h, fps, gop, bitrate, qp);
	*out = e;
	return 0;
}

static int w4p_send(struct oes_w4enc *e, struct w4p_hdr *hd, const void *data)
{
	if (e->dead)
		return -EPIPE;
	if (write_full(e->in_fd, hd, sizeof(*hd), W4P_TIMEOUT_MS) < 0 ||
	    (hd->len && write_full(e->in_fd, data, hd->len, W4P_TIMEOUT_MS) < 0)) {
		e->dead = 1;
		e->errors++;
		return -EPIPE;
	}
	return 0;
}

int oes_w4enc_encode(struct oes_w4enc *e, const uint8_t *y, int y_stride,
		     const uint8_t *uv, int uv_stride, int fmt, int idr,
		     uint8_t *out, size_t outcap, int *is_key)
{
	struct w4p_hdr hd;
	struct w4p_rep r;
	size_t ylen, uvlen, need;
	unsigned char *p;
	int row;

	if (is_key)
		*is_key = 0;
	if (!e || e->dead || !y || !uv || !out)
		return -EINVAL;

	ylen = (size_t)y_stride * (size_t)e->h;
	uvlen = (size_t)uv_stride * (size_t)(e->h / 2);
	need = ylen + uvlen;

	if (e->scratch_cap < need) {
		unsigned char *nb = realloc(e->scratch, need);

		if (!nb)
			return -ENOMEM;
		e->scratch = nb;
		e->scratch_cap = need;
	}

	/* 拼成连续的 y + uv（worker 侧按同样 stride 还原） */
	p = e->scratch;
	for (row = 0; row < e->h; row++) {
		memcpy(p, y + (size_t)row * y_stride, (size_t)y_stride);
		p += y_stride;
	}
	for (row = 0; row < e->h / 2; row++) {
		memcpy(p, uv + (size_t)row * uv_stride, (size_t)uv_stride);
		p += uv_stride;
	}

	memset(&hd, 0, sizeof(hd));
	hd.cmd = W4P_CMD_ENC;
	hd.len = (uint32_t)need;
	hd.fmt = (uint32_t)fmt;
	hd.idr = (uint32_t)(idr ? 1 : 0);
	hd.ys = (uint32_t)y_stride;
	hd.us = (uint32_t)uv_stride;

	if (w4p_send(e, &hd, e->scratch) < 0)
		return -EPIPE;
	if (read_full(e->out_fd, &r, sizeof(r), W4P_TIMEOUT_MS) < 0) {
		e->dead = 1;
		e->errors++;
		return -ETIMEDOUT;
	}
	if (r.status < 0) {
		e->errors++;
		return r.status;
	}
	if (r.len == 0)
		return 0;
	if (r.len > outcap) {
		e->errors++;
		return -ENOSPC;
	}
	if (read_full(e->out_fd, out, r.len, W4P_TIMEOUT_MS) < 0) {
		e->dead = 1;
		e->errors++;
		return -EPIPE;
	}
	e->frames++;
	if (is_key)
		*is_key = (int)(r.key != 0);
	return (int)r.len;
}

void oes_w4enc_set_qp(struct oes_w4enc *e, int qp)
{
	struct w4p_hdr hd;

	if (!e || e->dead)
		return;
	if (qp < 12)
		qp = 12;
	if (qp > 48)
		qp = 48;
	memset(&hd, 0, sizeof(hd));
	hd.cmd = W4P_CMD_QP;
	hd.qp = (uint32_t)qp;
	w4p_send(e, &hd, NULL);
}

void oes_w4enc_close(struct oes_w4enc *e)
{
	int st;
	int i;

	if (!e)
		return;

	if (e->in_fd >= 0 && !e->dead) {
		struct w4p_hdr hd;

		memset(&hd, 0, sizeof(hd));
		hd.cmd = W4P_CMD_EXIT;
		write_full(e->in_fd, &hd, sizeof(hd), 1000);
	}
	if (e->in_fd >= 0)
		close(e->in_fd);
	if (e->out_fd >= 0)
		close(e->out_fd);
	e->in_fd = e->out_fd = -1;

	/* 给 worker 1.5 秒体面退出，超时强杀 */
	for (i = 0; i < 15; i++) {
		pid_t k = waitpid(e->pid, &st, WNOHANG);

		if (k == e->pid)
			goto out;
		usleep(100000);
	}
	kill(e->pid, SIGKILL);
	waitpid(e->pid, &st, 0);
out:
	w4p_log("worker 结束 pid=%d 帧=%lu 错=%lu", (int)e->pid, e->frames,
		e->errors);
	free(e->scratch);
	free(e);
}

unsigned long oes_w4enc_frames(const struct oes_w4enc *e)
{
	return e ? e->frames : 0;
}

unsigned long oes_w4enc_errors(const struct oes_w4enc *e)
{
	return e ? e->errors : 0;
}
