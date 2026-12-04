/* w4test.c - oes_w4enc 单体验证：I420 裸流 -> HEVC 裸流 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

#include "oes_w4enc.h"

static double now_ms(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

int main(int argc, char **argv)
{
	int w, h, frames, qp, bitrate, gop;
	const char *in, *outp;
	FILE *fi, *fo;
	struct oes_w4enc *e = NULL;
	unsigned char *i420 = NULL, *nv12 = NULL, *bs = NULL;
	size_t ysz, csz, uvsz;
	int i, n, total = 0, keys = 0;
	double t0, t1;

	if (argc < 7) {
		fprintf(stderr,
			"用法: %s <w> <h> <frames> <qp> <bitrate> <gop> <in.yuv> <out.265>\n",
			argv[0]);
		return 2;
	}
	w = atoi(argv[1]);
	h = atoi(argv[2]);
	frames = atoi(argv[3]);
	qp = atoi(argv[4]);
	bitrate = atoi(argv[5]);
	gop = atoi(argv[6]);
	in = argv[7];
	outp = argv[8];

	ysz = (size_t)w * h;
	csz = (size_t)(w / 2) * (h / 2);
	uvsz = csz * 2;

	i420 = malloc(ysz + uvsz);
	nv12 = malloc(ysz + uvsz);
	bs = malloc(8 << 20);
	if (!i420 || !nv12 || !bs) {
		fprintf(stderr, "内存不足\n");
		return 1;
	}

	fi = fopen(in, "rb");
	if (!fi) {
		perror("打开输入");
		return 1;
	}
	fo = fopen(outp, "wb");
	if (!fo) {
		perror("打开输出");
		return 1;
	}

	if (oes_w4enc_open(&e, w, h, 30, gop, bitrate, qp) < 0) {
		fprintf(stderr, "打开编码会话失败\n");
		return 1;
	}

	t0 = now_ms();
	for (i = 0; i < frames; i++) {
		size_t got = fread(i420, 1, ysz + uvsz, fi);

		if (got < ysz + uvsz) {
			printf("输入只够 %d 帧\n", i);
			break;
		}
		/* I420 -> NV12：Y 直拷，U/V 逐行交织 */
		memcpy(nv12, i420, ysz);
		{
			const unsigned char *u = i420 + ysz;
			const unsigned char *v = u + csz;
			unsigned char *d = nv12 + ysz;
			size_t k;

			for (k = 0; k < csz; k++) {
				d[k * 2] = u[k];
				d[k * 2 + 1] = v[k];
			}
		}
		{
			int key = 0;

			n = oes_w4enc_encode(e, nv12, w, nv12 + ysz, w,
					     OES_W4_FMT_NV12, 0, bs, 8 << 20, &key);
			if (n < 0) {
				fprintf(stderr, "第 %d 帧编码失败 %d\n", i, n);
				break;
			}
			if (n > 0) {
				fwrite(bs, 1, (size_t)n, fo);
				total += n;
				if (key)
					keys++;
			}
		}
	}
	/* 冲刷编码器内部延迟（Wave420 有 ~1 帧延迟） */
	for (i = 0; i < 3; i++) {
		int key = 0;

		n = oes_w4enc_encode(e, nv12, w, nv12 + ysz, w, OES_W4_FMT_NV12,
				     0, bs, 8 << 20, &key);
		if (n > 0) {
			fwrite(bs, 1, (size_t)n, fo);
			total += n;
		}
	}
	t1 = now_ms();

	printf("完成: %d 帧, %d 字节, 耗时 %.0f ms, %.1f fps, 编码器帧数=%lu 错=%lu\n",
	       frames, total, t1 - t0, frames * 1000.0 / (t1 - t0),
	       oes_w4enc_frames(e), oes_w4enc_errors(e));

	oes_w4enc_close(e);
	fclose(fi);
	fclose(fo);
	free(i420);
	free(nv12);
	free(bs);
	return 0;
}
