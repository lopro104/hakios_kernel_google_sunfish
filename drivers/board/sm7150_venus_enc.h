/*
 * The SM7150's video engine as an encoder (H.264, HEVC), included by sm7150_venus.c: a session of the encoder domain in
 * the place of the decoder's (one session at a time, `dc'), for a VideoToolbox encoder of ours in videocodecd
 * (iokit/BoardVideo.cpp, selectors 6 to 9).
 *
 * A frame is copied from the client's NV12 surface into an input buffer of the session (rows of a multiple of 128 bytes,
 * the chroma after a multiple of 32 rows; the last row and what is right of the picture repeated up to the 16 the codec
 * works in, so that the border it codes and crops costs nothing). Packets are Annex B; the parameter sets come as a
 * packet of their own first (F_CODECCONFIG). What is asked of the encoder (rate control, bit rate, key frames, profile)
 * is the client's: a list of { property, words, the words }, of those enc_prop_ok() knows only. One that the
 * firmware does not know is said and left out.
 *
 * The facts (packets, properties, their order) are downstream msm-4.14's msm_vidc: vidc_hfi*.h, msm_venc.c,
 * msm_vidc_decide_work_mode()/_work_route() for this chip's VPU5.
 */
#define HFI_DOMAIN_ENCODER      1u
#define P_FRAME_RATE            0x2001u         /* { buffer, frames a second in 16.16 } */
#define P_VENC_REQUEST_SYNC     0x2006004u
#define F_SYNC                  0x20u
#define F_CODECCONFIG           0x80u
#define ERR_UNSUP_PROPERTY      0x1007u
#define ERR_UNSUP_SETTING       0x1008u
#define ENC_PROP_WORDS          20u             /* the longest property's */
#define ENC_LIST_WORDS          512u

static struct { uint32_t len, off; } enc_got[32];       /* dc.opb[i]'s packet: bytes, where */

/*
 * What a client may set. Only what leaves the core's second half (mvs1, "CVP") alone: the firmware has it look at every
 * picture first for a variable bit rate and for B frames, and its first read of memory is refused on its own bus here
 * ("NOC error: CVP access fault", an address the first half uses; nothing at the SMMU) -- and the phone resets a second
 * later. Tried without effect, 12-24: mvs1 powered before the firmware's first start and in downstream's order, other
 * addresses. For a constant bit rate the firmware does without (its "cvp_enabled: 0"), and mvs1 stays off.
 */
#define P_VENC_RATE_CONTROL     0x2005004u
#define RC_CBR_VFR              0x1000004u
#define RC_CBR_CFR              0x1000005u
#define P_VENC_INTRA_PERIOD     0x2006003u      /* { P frames, B frames } between key frames */

static bool
enc_prop_ok(uint32_t id, const uint32_t *w, uint32_t n)
{
	switch (id) {
	case P_VENC_RATE_CONTROL:
		return n == 1 && (w[0] == RC_CBR_VFR || w[0] == RC_CBR_CFR);
	case P_VENC_INTRA_PERIOD:
		return n == 2 && w[1] == 0;
	case P_FRAME_RATE:
	case 0x1005u:                   /* profile, level */
	case P_WORK_MODE:
	case P_WORK_ROUTE:
	case 0x2005002u:                /* H.264: the entropy coder */
	case 0x2005003u:                /* the deblocking filter */
	case 0x2005009u:                /* the range of QPs */
	case 0x200501du:                /* the colours, in the parameter sets */
	case 0x200501eu:                /* the timing, there too */
	case 0x2005025u:                /* H.264: 8x8 transforms */
	case 0x2005027u:                /* rate control without the time stamps */
	case 0x2006001u:                /* the bit rate */
	case 0x2006002u:                /* key frames between IDRs */
	case P_VENC_REQUEST_SYNC:
	case 0x2006008u:                /* the parameter sets again with each key frame */
		return true;
	default:
		return false;
	}
}

static bool
enc_set(uint32_t id, const uint32_t *w, uint32_t n)
{
	uint32_t p[5 + ENC_PROP_WORDS] = { 20 + 4 * n, S_SET_PROP, SESSION_ID, 1, id };

	if (n > ENC_PROP_WORDS) {
		return false;
	}
	memcpy(&p[5], w, 4 * n);
	if (!q_write(p) || !q_wait(0, 3)) {
		return false;
	}
	if (dc.err == ERR_UNSUP_PROPERTY || dc.err == ERR_UNSUP_SETTING) {
		say("venus: encoder property %#x (%#x) not taken (%#x)\n", id, n != 0 ? w[0] : 0, dc.err);
		dc.err = 0;
	}
	return dc.err == 0;
}

/* a client's list, already in the kernel */
static int
enc_set_list(const uint32_t *l, uint32_t words)
{
	for (uint32_t k = 0; k < words;) {
		if (words - k < 2 || l[k + 1] > ENC_PROP_WORDS || l[k + 1] > words - k - 2 ||
		    !enc_prop_ok(l[k], &l[k + 2], l[k + 1])) {
			return EINVAL;
		}
		if (!enc_set(l[k], &l[k + 2], l[k + 1])) {
			return EIO;
		}
		k += 2 + l[k + 1];
	}
	return 0;
}

static void
enc_packet(int n)
{
	uint32_t p[32];

	memcpy(p, pkt, 4u * (unsigned)MIN(n, 32));
	if (p[1] == M_EBD && n >= 8) {
		struct vb *b = find_vb(dc.in, dc.nin, p[7]);

		if (b != NULL) {
			b->fw = false;
		}
		if (p[3] != 0) {
			say("venus: the encoder gave picture %#x back with error %#x\n", p[7], p[3]);
		}
	} else if (p[1] == M_FBD && n >= 17) {
		struct vb *b = find_vb(dc.opb, dc.nopb, p[16]);

		if (p[5] != 0) {
			say("venus: packet %#x came back with error %#x\n", p[16], p[5]);
		}
		if (b == NULL) {
			return;
		}
		if (p[12] != 0 && p[10] <= b->size && p[12] <= b->size - p[10] && dc.nready < READY) {
			enc_got[b - dc.opb].len = p[12];
			enc_got[b - dc.opb].off = p[10];
			dc.ready[dc.nready].iova = p[16];
			dc.ready[dc.nready].tag = ((uint64_t)p[3] << 32) | p[4];
			dc.ready[dc.nready++].flags = p[6];     /* (still ours: b->fw until it is taken) */
		} else {
			b->fw = false;
			if (!(p[6] & F_EOS)) {
				ftb(0, b);
			}
		}
		if (p[6] & F_EOS) {
			dc.eos = true;
		}
	} else if (p[1] == HFI_MSG_EVENT_NOTIFY && n >= 6) {
		if (p[3] == EV_SESSION_ERR) {
			dc.err = p[4];
			if (p[4] != ERR_UNSUP_PROPERTY && p[4] != ERR_UNSUP_SETTING) {
				say("venus: encoder session error %#x (%#x)\n", p[4], p[5]);
			}
		} else {
			say("venus: encoder event %#x (%#x %#x)\n", p[3], p[4], p[5]);
		}
	}
}

static int
enc_start(uint32_t codec, const uint32_t *list, uint32_t words)
{
	static const uint32_t internal[] = { 6, 7, 8, 4, 5 };       /* scratch, _1, _2, persist, _1 (recon, 9, is a count only) */
	const uint32_t init[5] = { 20, HFI_CMD_SYS_SESSION_INIT, SESSION_ID, HFI_DOMAIN_ENCODER, codec };
	uint32_t *r, nin, nout, isz, osz;
	int error;

	if (!q_write(init) || !q_wait(HFI_MSG_SYS_SESSION_INIT_DONE, 1000) || pkt[3] != 0) {
		say("venus: no encoder session (%#x)\n", pkt[3]);
		return EIO;
	}
	on_packet = enc_packet;
	if (!set_prop(P_FRAME_SIZE, B_INPUT, dc.w, dc.h, 3) || !set_prop(P_FRAME_SIZE, B_OUTPUT, dc.w, dc.h, 3) ||
	    !set_prop(P_FMT_SEL, B_INPUT, CF_NV12, 0, 2) || !set_prop(P_WORK_MODE, 2, 0, 0, 1) ||
	    !set_prop(P_WORK_ROUTE, 2, 0, 0, 1) || !set_prop(P_VENC_RATE_CONTROL, RC_CBR_CFR, 0, 0, 1)) {
		return EIO;
	}
	if ((error = enc_set_list(list, words)) != 0) {
		return error;
	}
	if (!get_bufreq()) {
		return EIO;
	}
	r = req_of(B_INPUT);
	nin = MIN(MAX(r != NULL ? MAX(r[4], r[5]) : 0, 4u), 8u);
	isz = MAX(r != NULL ? r[1] : 0, dc.ystride * dc.yscan * 3 / 2);
	r = req_of(B_OUTPUT);
	nout = MIN(MAX(r != NULL ? MAX(r[4], r[5]) : 0, 6u), 16u);
	osz = MAX(r != NULL ? r[1] : 0, dc.w * dc.h / 2 + 0x1000);
	osz = align_up(osz, 0x1000);
	isz = align_up(isz, 0x1000);
	if (!set_prop(P_BUF_COUNT, B_INPUT, nin, nin, 3) || !set_prop(P_BUF_COUNT, B_OUTPUT, nout, nout, 3) ||
	    !set_prop(P_BUF_SIZE_MIN, B_OUTPUT, osz, 0, 2) || !get_bufreq()) {
		return EIO;
	}
	for (unsigned t = 0; t < sizeof(internal) / sizeof(internal[0]); t++) {
		uint32_t count;

		r = req_of(internal[t]);
		count = r != NULL ? (r[5] != 0 ? r[5] : r[3]) : 0;
		for (uint32_t i = 0; r != NULL && r[1] != 0 && i < count && dc.nintl < 16; i++) {
			uint32_t at = balloc(r[1]);

			if (at == 0 || !buf_cmd(internal[t], at, r[1], false)) {
				return ENOMEM;
			}
			dc.intl[dc.nintl] = (struct vb){ at, r[1], true };
			dc.intl_type[dc.nintl++] = internal[t];
		}
	}
	if (!q_wait(0, 20) || dc.err != 0) {
		return EIO;
	}
	for (dc.nin = 0; dc.nin < (int)nin; dc.nin++) {
		dc.in[dc.nin] = (struct vb){ balloc(isz), isz, false };
		if (dc.in[dc.nin].iova == 0) {
			return ENOMEM;
		}
	}
	for (dc.nopb = 0; dc.nopb < (int)nout; dc.nopb++) {
		dc.opb[dc.nopb] = (struct vb){ balloc(osz), osz, false };
		if (dc.opb[dc.nopb].iova == 0) {
			return ENOMEM;
		}
	}
	if (!sess_cmd(S_LOAD_RES) || !q_wait(M_LOAD_DONE, 1000) || !sess_cmd(S_START)) {
		return EIO;
	}
	dc.started = true;
	if (!q_wait(M_START_DONE, 1000) || dc.err != 0) {
		return EIO;
	}
	for (int i = 0; i < dc.nopb; i++) {
		ftb(0, &dc.opb[i]);
	}
	say("venus: %u pictures of %u bytes, %u packets of %u, %d internal buffers; %u KiB\n", nin, isz, nout, osz, dc.nintl,
	    dc.top >> 10);
	return 0;
}

/* `list': `words' words of the caller's (user space), as enc_set_list() reads them */
int hakios_venus_enc_open(uint32_t width, uint32_t height, int hevc, uint64_t list, uint32_t words);
int
hakios_venus_enc_open(uint32_t width, uint32_t height, int hevc, uint64_t list, uint32_t words)
{
	uint32_t *l;
	int error;

	if (width < 128 || height < 128 || width > 4096 || height > 2304 || (width & 1) != 0 || (height & 1) != 0 ||
	    words > ENC_LIST_WORDS) {
		return EINVAL;
	}
	l = kalloc_data(ENC_LIST_WORDS * 4, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	if (words != 0 && copyin((user_addr_t)list, l, words * 4) != 0) {
		kfree_data(l, ENC_LIST_WORDS * 4);
		return EFAULT;
	}
	lck_mtx_lock(&power_lock);
	(void)thread_call_cancel(idle_call);
	if (!svc_up) {
		error = ENODEV;
	} else if (dc.started || dc.service) {
		error = EBUSY;
	} else if (!core_up()) {
		error = ENODEV;
	} else {
		bfree_all();
		memset(&dc, 0, sizeof(dc));
		memset(&st, 0, sizeof(st));
		dc.w = width;
		dc.h = height;
		dc.service = true;
		dc.enc = true;
		nv12_layout();
		error = enc_start(hevc ? HFI_CODEC_HEVC : HFI_CODEC_H264, l, words);
		if (error != 0) {
			say("venus: a %ux%u encoder did not start (%d, %#x)\n", width, height, error, dc.err);
			dec_close();
			bfree_all();
			memset(&dc, 0, sizeof(dc));
		} else {
			say("venus: a %ux%u %s encoder for VideoToolbox\n", width, height, hevc ? "HEVC" : "H.264");
		}
	}
	if (!dc.service) {
		idle_arm();
	}
	lck_mtx_unlock(&power_lock);
	kfree_data(l, ENC_LIST_WORDS * 4);
	return error;
}

/* the client's list while the session runs (a new bit rate, a key frame now) */
int hakios_venus_enc_set(uint64_t list, uint32_t words);
int
hakios_venus_enc_set(uint64_t list, uint32_t words)
{
	uint32_t l[64];

	if (!dc.enc || !dc.started) {
		return ENXIO;
	}
	if (words == 0 || words > 64) {
		return EINVAL;
	}
	return copyin((user_addr_t)list, l, words * 4) != 0 ? EFAULT : enc_set_list(l, words);
}

/* a plane of `w' bytes by `h' rows into one of `stride' by `rows', its last column (of `unit' bytes) and row repeated */
static void
enc_plane(uint8_t *d, uint32_t stride, uint32_t rows, const uint8_t *s, uint32_t s_stride, uint32_t s_rows, uint32_t w,
    uint32_t h, uint32_t unit)
{
	uint32_t edge = MIN(align_up(w, 16), stride);

	w = MIN(w, s_stride);
	h = MIN(h, s_rows);
	for (uint32_t r = 0; r < h; r++) {
		uint8_t *to = d + (size_t)r * stride;

		memcpy(to, s + (size_t)r * s_stride, w);
		for (uint32_t x = w; x < edge; x++) {
			to[x] = to[x - unit];
		}
	}
	for (uint32_t r = h; r < rows; r++) {
		memcpy(d + (size_t)r * stride, d + (size_t)(h - 1) * stride, edge);
	}
}

/*
 * One picture (`src': a surface's planes in the kernel; NULL: the end of the stream) with the tag its packet will have.
 * EAGAIN: every input buffer is with the core still after `ms': take packets, then again.
 */
int hakios_venus_enc_frame(const struct hakios_venus_dst *src, uint64_t tag, uint32_t ms);
int
hakios_venus_enc_frame(const struct hakios_venus_dst *src, uint64_t tag, uint32_t ms)
{
	struct vb *b = NULL;
	uint32_t bytes = dc.ystride * dc.yscan * 3 / 2;
	uint64_t t0;
	uint8_t *d;

	if (!dc.enc || !dc.started) {
		return ENXIO;
	}
	for (uint32_t t = 0;; t++) {
		if (!svc_pump(0)) {
			return EIO;
		}
		for (int i = 0; i < dc.nin && b == NULL; i++) {
			if (!dc.in[i].fw) {
				b = &dc.in[i];
			}
		}
		if (b != NULL) {
			break;
		}
		if (t >= ms) {
			st.input_waits++;
			return EAGAIN;
		}
		sleep_ms(1);
	}
	t0 = mach_absolute_time();
	if (src != NULL) {
		if (src->y_rows == 0 || src->c_rows == 0 || src->y_stride < 16 || src->c_stride < 16 || (d = host(b->iova)) == NULL) {
			return EINVAL;
		}
		enc_plane(d, dc.ystride, dc.yscan, src->y, src->y_stride, src->y_rows, dc.w, dc.h, 1);
		enc_plane(d + (size_t)dc.ystride * dc.yscan, dc.ystride, dc.yscan / 2, src->c, src->c_stride, src->c_rows, dc.w,
		    dc.h / 2, 2);
		bflush(b->iova, bytes);
	}
	{
		const uint32_t e[16] = { 64, S_ETB, SESSION_ID, 0, (uint32_t)(tag >> 32), (uint32_t)tag, src != NULL ? F_EOF : F_EOS,
			                 0, 0, b->size, src != NULL ? bytes : 0, 0, b->iova, b->iova, 0, 0 };

		__asm__ volatile ("dsb sy" ::: "memory");
		b->fw = true;
		st.decodes++;
		st.decode_abs += mach_absolute_time() - t0;
		return q_write(e) ? 0 : EIO;
	}
}

/*
 * The oldest packet into the caller's memory at `data' (room for `room' bytes), its length, tag and flags (F_SYNC: a key
 * frame, F_CODECCONFIG: the parameter sets, F_EOS: the last). E2BIG: it needs more room, and stays. EAGAIN: none yet after
 * `ms'; ENOENT: the end of the stream and none left.
 */
int hakios_venus_enc_take(uint32_t ms, uint64_t data, uint32_t room, uint32_t *len, uint64_t *tag, uint32_t *flags);
int
hakios_venus_enc_take(uint32_t ms, uint64_t data, uint32_t room, uint32_t *len, uint64_t *tag, uint32_t *flags)
{
	struct vb *b;
	uint32_t i;
	int error;

	if (!dc.enc || !dc.started) {
		return ENXIO;
	}
	for (uint32_t t = 0; dc.nready == 0; t++) {
		if (!svc_pump(0)) {
			return EIO;
		}
		if (dc.nready != 0) {
			break;
		}
		if (dc.eos || t >= ms) {
			st.empty++;
			return dc.eos ? ENOENT : EAGAIN;
		}
		sleep_ms(1);
	}
	b = find_vb(dc.opb, dc.nopb, dc.ready[0].iova);
	if (b == NULL) {
		return EIO;
	}
	i = (uint32_t)(b - dc.opb);
	*len = enc_got[i].len;
	*tag = dc.ready[0].tag;
	*flags = dc.ready[0].flags;
	if (enc_got[i].len > room) {
		return E2BIG;
	}
	bflush(b->iova, enc_got[i].off + enc_got[i].len);
	error = copyout(host(b->iova) + enc_got[i].off, (user_addr_t)data, enc_got[i].len);
	dc.nready--;
	memmove(&dc.ready[0], &dc.ready[1], sizeof(dc.ready[0]) * (unsigned)dc.nready);
	b->fw = false;
	if (!dc.eos) {
		ftb(0, b);
	}
	st.frames++;
	return error != 0 ? EFAULT : 0;
}
