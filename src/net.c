#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#define sock_close   closesocket
#define sock_read(s, b, n)  recv((s), (char *)(b), (int)(n), 0)
#define sock_write(s, b, n) send((s), (const char *)(b), (int)(n), 0)
#define SHUT_RDWR    SD_BOTH
#define usleep(us)   Sleep((DWORD)((us) / 1000))
#define sleep(s)     Sleep((DWORD)((s) * 1000))
static void net_os_init(void) {
	static int done;
	if (!done) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); done = 1; }
}
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#define sock_close   close
#define sock_read(s, b, n)  read((s), (b), (n))
#define sock_write(s, b, n) write((s), (b), (n))
static void net_os_init(void) {}
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <sodium.h>
#include "net.h"
#include "audio.h"
#include "milna.h"

#define LOG(...) do { fprintf(stderr, "[milna] " __VA_ARGS__); fputc('\n', stderr); } while (0)

#define MAX_PEERS 16
#define VCHUNK    1200            /* udp-safe video chunk payload */
#define VFRAME_MAX (768 * 1024)
#define HDR 8

static int json_get(const char *json, const char *key, char *buf, size_t cap) {
	char pat[64]; snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *k = strstr(json, pat);
	if (!k) return 0;
	const char *c = strchr(k + strlen(pat), ':'); if (!c) return 0;
	const char *q = strchr(c, '"'); if (!q) return 0;
	q++;
	size_t o = 0;
	while (*q && *q != '"' && o + 1 < cap) {
		if (*q == '\\' && q[1]) {
			q++;
			buf[o++] = (*q == 'n') ? '\n' : (*q == 'r') ? '\r' :
			           (*q == 't') ? '\t' : *q;
		} else buf[o++] = *q;
		q++;
	}
	buf[o] = 0;
	return 1;
}
static int json_get_int(const char *json, const char *key, int *out) {
	char pat[64]; snprintf(pat, sizeof(pat), "\"%s\"", key);
	const char *k = strstr(json, pat);
	if (!k) return 0;
	const char *c = strchr(k + strlen(pat), ':'); if (!c) return 0;
	c++;
	while (*c == ' ') c++;
	if (*c < '0' || *c > '9') return 0;
	*out = atoi(c);
	return 1;
}
static void json_escape(const char *in, char *out, size_t cap) {
	size_t o = 0;
	for (const char *p = in; *p && o + 2 < cap; p++) {
		if (*p == '"' || *p == '\\') { out[o++] = '\\'; out[o++] = *p; }
		else if (*p == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
		else out[o++] = *p;
	}
	out[o] = 0;
}

/* ---- peer table (slot-indexed; roster + crypto keys) ---- */
static struct peer {
	int used;
	char id[32], name[32];
	uint8_t key[crypto_secretbox_KEYBYTES];   /* their sender key */
	uint8_t nbase[16];
	int have_key;
	/* video reassembly, per source: [0]=camera [1]=screen */
	struct vasm { uint8_t *buf; int seq, len, got, cnt, key; } va[2];
	long last_kfreq;                          /* rate limit, seconds */
	int muted, deafened;                      /* their announced a/v state */
} P[MAX_PEERS];

static struct {
	int tcp, udp;                 /* sockets */
	struct sockaddr_in raddr;     /* relay addr (for udp) */
	pthread_t t_tcp, t_udp, t_tick;
	volatile int run;
	pthread_mutex_t mu;           /* guards P[], roster ops, tcp writes */

	char self_id[32];
	int self_slot;
	uint8_t token[16];
	int udp_ok;                   /* hello echoed back */

	/* my keys */
	uint8_t pk[crypto_box_PUBLICKEYBYTES], sk[crypto_box_SECRETKEYBYTES];
	uint8_t skey[crypto_secretbox_KEYBYTES];  /* my sender key */
	uint8_t snbase[16];
	atomic_uint aseq, vseq, saseq;   /* per-type packet sequence (saseq = screenshare audio) */
	atomic_int kf_wanted;
	atomic_int v_abandons;        /* incomplete video frames (loss signal) */
	int want;                     /* simulcast layer we receive (1 = high) */
	int want_high;                /* user/pin asked for high quality */
} N = { .tcp = -1, .udp = -1, .self_slot = -1 };

static net_video_fn v_handler;
static void *v_user;

/* ---- helpers ---- */
static void tcp_line(const char *line) {       /* send one control line */
	pthread_mutex_lock(&N.mu);
	if (N.tcp >= 0) {
		size_t n = strlen(line);
		(void)!sock_write(N.tcp, line, n);
		(void)!sock_write(N.tcp, "\n", 1);
	}
	pthread_mutex_unlock(&N.mu);
}

static void mk_nonce(uint8_t n24[24], const uint8_t nbase[16],
                     uint32_t seq, uint8_t type) {
	memcpy(n24, nbase, 16);
	n24[16] = seq; n24[17] = seq >> 8; n24[18] = seq >> 16; n24[19] = seq >> 24;
	n24[20] = type; n24[21] = n24[22] = n24[23] = 0;
}

static void udp_send_media(uint8_t type, uint8_t flags,
                           const uint8_t *pt, int len) {
	if (!N.udp_ok || N.self_slot < 0) return;
	uint32_t seq = (type == 2) ? atomic_fetch_add(&N.aseq, 1)
	             : (type == 4) ? atomic_fetch_add(&N.saseq, 1)
	             :               atomic_fetch_add(&N.vseq, 1);
	uint8_t pkt[HDR + VCHUNK + 64 + crypto_secretbox_MACBYTES];
	if (HDR + len + (int)crypto_secretbox_MACBYTES > (int)sizeof(pkt)) return;
	pkt[0] = 1; pkt[1] = type; pkt[2] = (uint8_t)N.self_slot; pkt[3] = flags;
	pkt[4] = seq; pkt[5] = seq >> 8; pkt[6] = seq >> 16; pkt[7] = seq >> 24;
	uint8_t nonce[24]; mk_nonce(nonce, N.snbase, seq, type);
	crypto_secretbox_easy(pkt + HDR, pt, (unsigned long long)len, nonce, N.skey);
	sendto(N.udp, (const char *)pkt, HDR + len + crypto_secretbox_MACBYTES, 0,
	       (struct sockaddr *)&N.raddr, sizeof(N.raddr));
}

/* the audio sink: one opus packet per call, from the audio thread */
static void net_sink(const uint8_t *opus, int len, void *user) {
	(void)user;
	static int first = 1;
	if (first && N.udp_ok) { LOG("first audio SENT (%d bytes)", len); first = 0; }
	udp_send_media(2, 0, opus, len);
}

/* screenshare/system audio sink: wire type 4 (music stream, separate from
 * voice type 2). uses its own sequence so it doesn't disturb voice FEC. */
static void net_share_sink(const uint8_t *opus, int len, void *user) {
	(void)user;
	udp_send_media(4, 0, opus, len);
}

int net_send_video(const uint8_t *frame, int len, int is_key, int is_screen,
                   int layer) {
	if (!N.udp_ok) return -1;
	if (layer < 0 || layer > 3) layer = 0;
	static uint16_t fseq_[2][4];
	uint16_t fseq = ++fseq_[!!is_screen][layer];
	int cnt = (len + (VCHUNK - 8) - 1) / (VCHUNK - 8);
	uint8_t chunk[VCHUNK];
	for (int i = 0; i < cnt; i++) {
		int n = len - i * (VCHUNK - 8);
		if (n > VCHUNK - 8) n = VCHUNK - 8;
		chunk[0] = fseq & 0xff; chunk[1] = fseq >> 8;
		chunk[2] = i & 0xff;    chunk[3] = i >> 8;
		chunk[4] = cnt & 0xff;  chunk[5] = cnt >> 8;
		chunk[6] = (uint8_t)is_key;
		chunk[7] = (uint8_t)((is_screen ? 0x10 : 0) | layer);
		memcpy(chunk + 8, frame + i * (VCHUNK - 8), n);
		udp_send_media(3, (uint8_t)((is_key ? 1 : 0) | (layer << 1)),
		               chunk, n + 8);
	}
	return 0;
}

void net_set_video_handler(net_video_fn fn, void *user) {
	v_handler = fn; v_user = user;
}
int net_keyframe_wanted(void) {
	return atomic_exchange(&N.kf_wanted, 0);
}
int net_self_slot(void) { return N.self_slot; }

int net_peers(int slots[], char names[][32], int max) {
	pthread_mutex_lock(&N.mu);
	int n = 0;
	for (int s = 0; s < MAX_PEERS && n < max; s++)
		if (P[s].used) {
			slots[n] = s;
			snprintf(names[n], 32, "%s", P[s].name);
			n++;
		}
	pthread_mutex_unlock(&N.mu);
	return n;
}

int net_peer_state(int slot) {
	if (slot < 0 || slot >= MAX_PEERS) return 0;
	pthread_mutex_lock(&N.mu);
	int s = (P[slot].used ? (P[slot].muted ? 1 : 0) |
	                        (P[slot].deafened ? 2 : 0) : 0);
	pthread_mutex_unlock(&N.mu);
	return s;
}

static int my_muted, my_deaf;
void net_announce_state(int muted, int deaf) {
	my_muted = muted; my_deaf = deaf;
	if (N.tcp < 0) return;
	char line[128];
	snprintf(line, sizeof(line),
	         "{\"type\":\"state\",\"muted\":%d,\"deaf\":%d}", muted ? 1 : 0,
	         deaf ? 1 : 0);
	tcp_line(line);
}

static void send_my_key(const char *peer_id, const uint8_t *peer_pk) {
	uint8_t pt[48];
	memcpy(pt, N.skey, 32);
	memcpy(pt + 32, N.snbase, 16);
	uint8_t sealed[48 + crypto_box_SEALBYTES];
	crypto_box_seal(sealed, pt, sizeof(pt), peer_pk);
	char b64[256];
	sodium_bin2base64(b64, sizeof(b64), sealed, sizeof(sealed),
	                  sodium_base64_VARIANT_ORIGINAL);
	char line[400];
	snprintf(line, sizeof(line),
	         "{\"type\":\"key\",\"to\":\"%s\",\"blob\":\"%s\"}", peer_id, b64);
	tcp_line(line);
}

static void peer_add(const char *json) {
	char id[32], name[32] = "", pub[64];
	int slot;
	if (!json_get(json, "id", id, sizeof(id))) return;
	if (!json_get_int(json, "slot", &slot)) return;
	if (slot < 0 || slot >= MAX_PEERS) return;
	json_get(json, "name", name, sizeof(name));
	if (!json_get(json, "pub", pub, sizeof(pub))) return;

	uint8_t pk[crypto_box_PUBLICKEYBYTES];
	size_t pkn;
	if (sodium_base642bin(pk, sizeof(pk), pub, strlen(pub), NULL, &pkn,
	        NULL, sodium_base64_VARIANT_ORIGINAL) != 0 || pkn != sizeof(pk))
		return;

	pthread_mutex_lock(&N.mu);
	struct peer *p = &P[slot];
	memset(p, 0, sizeof(*p));
	p->used = 1;
	snprintf(p->id, sizeof(p->id), "%s", id);
	snprintf(p->name, sizeof(p->name), "%s", name[0] ? name : id);
	pthread_mutex_unlock(&N.mu);

	send_my_key(id, pk);
	/* tell the newcomer my current mute/deafen state so their roster shows
	 * the right badge immediately (state msgs are otherwise only on change) */
	if (my_muted || my_deaf) net_announce_state(my_muted, my_deaf);
	LOG("%s in slot %d", p->name, slot);
}

static void peer_del(const char *json) {
	int slot;
	if (!json_get_int(json, "slot", &slot)) return;
	if (slot < 0 || slot >= MAX_PEERS) return;
	pthread_mutex_lock(&N.mu);
	free(P[slot].va[0].buf); free(P[slot].va[1].buf);
	memset(&P[slot], 0, sizeof(P[slot]));
	pthread_mutex_unlock(&N.mu);
	streams_drop_slot(slot);   /* free this peer's video decoders (leak fix) */
	LOG("slot %d left", slot);
}

static void on_ctl(const char *json) {
	char type[16];
	if (!json_get(json, "type", type, sizeof(type))) return;

	if (!strcmp(type, "welcome")) {
		json_get(json, "id", N.self_id, sizeof(N.self_id));
		char tok[64];
		if (json_get(json, "token", tok, sizeof(tok))) {
			size_t tn;
			sodium_base642bin(N.token, 16, tok, strlen(tok), NULL, &tn,
			                  NULL, sodium_base64_VARIANT_ORIGINAL);
		}
		LOG("relay: id=%s", N.self_id);

	} else if (!strcmp(type, "joined")) {
		int slot;
		if (json_get_int(json, "slot", &slot)) {
			N.self_slot = slot;
			LOG("joined, my slot=%d", slot);
		}

	} else if (!strcmp(type, "peer") || !strcmp(type, "peer-joined")) {
		peer_add(json);

	} else if (!strcmp(type, "peer-left")) {
		peer_del(json);

	} else if (!strcmp(type, "state")) {
		char from[32]; int mu = 0, df = 0;
		if (json_get(json, "from", from, sizeof(from))) {
			json_get_int(json, "muted", &mu);
			json_get_int(json, "deaf", &df);
			pthread_mutex_lock(&N.mu);
			for (int i = 0; i < MAX_PEERS; i++)
				if (P[i].used && !strcmp(P[i].id, from)) {
					P[i].muted = mu; P[i].deafened = df; break;
				}
			pthread_mutex_unlock(&N.mu);
		}

	} else if (!strcmp(type, "key")) {
		char from[32], blob[256];
		if (!json_get(json, "from", from, sizeof(from))) return;
		if (!json_get(json, "blob", blob, sizeof(blob))) return;
		uint8_t sealed[48 + crypto_box_SEALBYTES];
		size_t sn;
		if (sodium_base642bin(sealed, sizeof(sealed), blob, strlen(blob),
		        NULL, &sn, NULL, sodium_base64_VARIANT_ORIGINAL) != 0 ||
		    sn != sizeof(sealed)) return;
		uint8_t pt[48];
		if (crypto_box_seal_open(pt, sealed, sizeof(sealed), N.pk, N.sk) != 0)
			return;
		pthread_mutex_lock(&N.mu);
		for (int s = 0; s < MAX_PEERS; s++)
			if (P[s].used && !strcmp(P[s].id, from)) {
				memcpy(P[s].key, pt, 32);
				memcpy(P[s].nbase, pt + 32, 16);
				P[s].have_key = 1;
				LOG("media key from %s", P[s].name);
				break;
			}
		pthread_mutex_unlock(&N.mu);

	} else if (!strcmp(type, "kfreq")) {
		atomic_store(&N.kf_wanted, 1);
	}
}

static void request_keyframe(struct peer *p) {
	long now = time(NULL);
	if (now - p->last_kfreq < 1) return;
	p->last_kfreq = now;
	char line[80];
	snprintf(line, sizeof(line),
	         "{\"type\":\"kfreq\",\"to\":\"%s\"}", p->id);
	tcp_line(line);
}

static void on_media(const uint8_t *pkt, int n) {
	if (n < HDR + (int)crypto_secretbox_MACBYTES) return;
	uint8_t type = pkt[1], slot = pkt[2];
	uint32_t seq = pkt[4] | pkt[5] << 8 | pkt[6] << 16 | (uint32_t)pkt[7] << 24;
	if (slot >= MAX_PEERS) return;
	struct peer *p = &P[slot];
	if (!p->used || !p->have_key) return;

	uint8_t nonce[24]; mk_nonce(nonce, p->nbase, seq, type);
	static uint8_t pt[VCHUNK + 64];
	int ptlen = n - HDR - crypto_secretbox_MACBYTES;
	if (ptlen <= 0 || ptlen > (int)sizeof(pt)) return;
	if (crypto_secretbox_open_easy(pt, pkt + HDR, n - HDR, nonce, p->key) != 0)
		return;   /* bad mac / wrong key: drop */

	if (type == 2) {                 /* audio: one opus packet */
		audio_recv_packet(slot, (int)seq, pt, ptlen);

	} else if (type == 4) {          /* screenshare/system audio (music) */
		audio_share_recv(slot, pt, ptlen);

	} else if (type == 3 && ptlen > 8) {   /* video chunk */
		int fseq = pt[0] | pt[1] << 8;
		int cnt  = pt[4] | pt[5] << 8;
		int key  = pt[6];
		int src  = (pt[7] >> 4) & 1;       /* 0=camera 1=screen */
		int dlen = ptlen - 8;
		int idx  = pt[2] | pt[3] << 8;
		/* reassembly buffers (p->va[].buf) are freed by peer_del on the TCP
		 * thread. hold N.mu across the buffer ops and RE-CHECK p->used after
		 * locking, so a peer leaving mid-frame can't free the buffer out
		 * from under this memcpy (was a use-after-free / data race). the
		 * critical section is just a memcpy, so it stays cheap. */
		uint8_t *done_buf = NULL; int done_len = 0, done_key = 0;
		pthread_mutex_lock(&N.mu);
		if (!p->used) { pthread_mutex_unlock(&N.mu); return; }
		struct vasm *a = &p->va[src];
		if (!a->buf) {
			a->buf = malloc(VFRAME_MAX);
			if (!a->buf) { pthread_mutex_unlock(&N.mu); return; }
			a->seq = -1;
		}
		if (fseq != a->seq) {
			if (a->seq >= 0 && a->got < a->cnt) {
				atomic_fetch_add(&N.v_abandons, 1);
				request_keyframe(p);     /* abandoned an incomplete frame */
			}
			a->seq = fseq; a->len = 0; a->got = 0; a->cnt = cnt;
			a->key = key;
		}
		long off = (long)idx * (VCHUNK - 8);
		if (off + dlen > VFRAME_MAX) { a->seq = -1; pthread_mutex_unlock(&N.mu); return; }
		memcpy(a->buf + off, pt + 8, dlen);
		a->got++;
		if (off + dlen > a->len) a->len = (int)(off + dlen);
		if (a->got == a->cnt && v_handler) {
			static int first = 1;
			if (first) { LOG("first video frame RECEIVED (slot %d, %d bytes)", slot, a->len); first = 0; }
			/* copy the completed frame into a private buffer UNDER the lock,
			 * so peer_del freeing a->buf can't race the decode. decode the
			 * copy after unlocking (the decoder can be slow and must not
			 * hold the peer lock). */
			done_buf = malloc((size_t)a->len);
			if (done_buf) {
				memcpy(done_buf, a->buf, (size_t)a->len);
				done_len = a->len; done_key = a->key;
			}
		}
		pthread_mutex_unlock(&N.mu);
		if (done_buf) {
			v_handler(slot, done_buf, done_len, done_key, src, v_user);
			free(done_buf);
		}
	}
}

/* ---- threads ---- */
static void *tcp_main(void *arg) {
	(void)arg;
	char buf[8192]; int fill = 0;
	while (N.run) {
		long r = sock_read(N.tcp, buf + fill, sizeof(buf) - 1 - fill);
		if (r <= 0) break;
		fill += (int)r;
		buf[fill] = 0;
		char *line = buf, *nl;
		while ((nl = strchr(line, '\n'))) {
			*nl = 0;
			on_ctl(line);
			line = nl + 1;
		}
		fill = (int)strlen(line);
		memmove(buf, line, fill);
	}
	if (N.run) LOG("control connection lost");
	return NULL;
}

static void *udp_main(void *arg) {
	(void)arg;
	uint8_t pkt[2048];
	while (N.run) {
		long n = sock_read(N.udp, pkt, sizeof(pkt));
		if (n <= 0) { if (!N.run) break; continue; }
		if (n >= HDR && pkt[0] == 1) {
			if (pkt[1] == 1) {           /* hello echo: udp path works */
				if (!N.udp_ok) LOG("udp media path up");
				N.udp_ok = 1;
			} else on_media(pkt, (int)n);
		}
	}
	return NULL;
}

static void send_hello(void) {
	uint8_t pkt[HDR + 16] = {0};
	pkt[0] = 1; pkt[1] = 1;
	memcpy(pkt + HDR, N.token, 16);
	sendto(N.udp, (const char *)pkt, sizeof(pkt), 0,
	       (struct sockaddr *)&N.raddr, sizeof(N.raddr));
}

static void kfreq_all(void) {
	pthread_mutex_lock(&N.mu);
	char ids[MAX_PEERS][32]; int n = 0;
	for (int s = 0; s < MAX_PEERS; s++)
		if (P[s].used) snprintf(ids[n++], 32, "%s", P[s].id);
	pthread_mutex_unlock(&N.mu);
	for (int i = 0; i < n; i++) {
		char line[80];
		snprintf(line, sizeof(line),
		         "{\"type\":\"kfreq\",\"to\":\"%s\"}", ids[i]);
		tcp_line(line);
	}
}

static void set_layer(int want);
void net_want_high(int hi) {   /* ui: request high-quality video (pin/quality) */
	N.want_high = hi;
	set_layer(hi ? 1 : 0);
}

static void set_layer(int want) {
	N.want = want;
	char line[48];
	snprintf(line, sizeof(line), "{\"type\":\"layer\",\"want\":%d}", want);
	tcp_line(line);
	kfreq_all();   /* start the new layer on a keyframe asap */
}

static void *tick_main(void *arg) {
	(void)arg;
	int win[5] = {0}, wi = 0, sec = 0, clean = 0;
	while (N.run) {
		send_hello();                /* bind + keepalive + nat refresh */
		if (++sec >= 15) sec = 0;
		win[wi] = atomic_exchange(&N.v_abandons, 0);
		wi = (wi + 1) % 5;
		int recent = win[0] + win[1] + win[2] + win[3] + win[4];
		clean = win[(wi + 4) % 5] ? 0 : clean + 1;
		if (N.want == 1 && recent >= 3) {
			set_layer(0);   /* loss: drop to low layer (silent) */
		} else if (N.want == 0 && clean >= 30 && N.want_high) {
			set_layer(1);   /* recovered AND user wants high: climb back */
		}
		sleep(1);
	}
	return NULL;
}

int net_join(const char *server, const char *room, const char *name) {
	net_os_init();
	if (sodium_init() < 0) return -1;
	pthread_mutex_init(&N.mu, NULL);

	char host[128]; int port = 9292;
	const char *s = server;
	if (!strncmp(s, "ws://", 5)) s += 5;
	snprintf(host, sizeof(host), "%s", s);
	char *slash = strchr(host, '/'); if (slash) *slash = 0;
	char *colon = strrchr(host, ':');
	if (colon) { *colon = 0; port = atoi(colon + 1); }

	struct addrinfo hints = {0}, *res;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	char ports[8]; snprintf(ports, sizeof(ports), "%d", port);
	if (getaddrinfo(host, ports, &hints, &res) != 0 || !res) {
		LOG("cannot resolve %s", host); return -2;
	}

	N.tcp = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(N.tcp, res->ai_addr, (int)res->ai_addrlen) != 0) {
		LOG("control connect failed"); sock_close(N.tcp); N.tcp = -1;
		freeaddrinfo(res); return -3;
	}
	{ int one = 1;
	  setsockopt(N.tcp, IPPROTO_TCP, TCP_NODELAY,
	             (const char *)&one, sizeof(one)); }
	memcpy(&N.raddr, res->ai_addr, sizeof(N.raddr));
	N.raddr.sin_port = htons((uint16_t)port);
	freeaddrinfo(res);

	N.udp = socket(AF_INET, SOCK_DGRAM, 0);
	if (N.udp >= 0) {
		int tos = 0xB8;
		setsockopt(N.udp, IPPROTO_IP, IP_TOS,
		           (const char *)&tos, sizeof(tos));
		int rcv = 1 << 20;   /* 1 MiB */
		setsockopt(N.udp, SOL_SOCKET, SO_RCVBUF,
		           (const char *)&rcv, sizeof(rcv));
	}

	/* identity + sender key for this session */
	crypto_box_keypair(N.pk, N.sk);
	randombytes_buf(N.skey, sizeof(N.skey));
	randombytes_buf(N.snbase, sizeof(N.snbase));
	atomic_store(&N.aseq, 0); atomic_store(&N.vseq, 0); atomic_store(&N.saseq, 0);
	N.udp_ok = 0; N.self_slot = -1; N.want = 0; N.want_high = 0;   /* LOCKED low */
	atomic_store(&N.v_abandons, 0);
	memset(P, 0, sizeof(P));

	N.run = 1;
	pthread_create(&N.t_tcp, NULL, tcp_main, NULL);

	char pub[64];
	sodium_bin2base64(pub, sizeof(pub), N.pk, sizeof(N.pk),
	                  sodium_base64_VARIANT_ORIGINAL);
	char esc[64]; json_escape(name && name[0] ? name : "anon", esc, sizeof(esc));
	char line[300];
	snprintf(line, sizeof(line),
	         "{\"type\":\"join\",\"room\":\"%s\",\"name\":\"%s\",\"pub\":\"%s\"}",
	         room, esc, pub);
	tcp_line(line);

	for (int i = 0; i < 250 && N.self_slot < 0; i++)
		usleep(20 * 1000);
	if (N.self_slot < 0) { LOG("no welcome from relay"); }
	pthread_create(&N.t_udp, NULL, udp_main, NULL);
	pthread_create(&N.t_tick, NULL, tick_main, NULL);

	audio_share_set_sink(net_share_sink);
	return audio_start(net_sink, NULL);
}

void net_leave(void) {
	audio_stop();
	tcp_line("{\"type\":\"leave\"}");
	N.run = 0;
	pthread_mutex_lock(&N.mu);
	int tcp = N.tcp, udp = N.udp;
	N.tcp = N.udp = -1;
	pthread_mutex_unlock(&N.mu);
	if (tcp >= 0) { shutdown(tcp, SHUT_RDWR); sock_close(tcp); }
	if (udp >= 0) sock_close(udp);
	pthread_join(N.t_tcp, NULL);
	pthread_join(N.t_udp, NULL);
	pthread_join(N.t_tick, NULL);
	pthread_mutex_lock(&N.mu);
	for (int s = 0; s < MAX_PEERS; s++) { free(P[s].va[0].buf); free(P[s].va[1].buf); }
	memset(P, 0, sizeof(P));
	N.udp_ok = 0; N.self_slot = -1;
	pthread_mutex_unlock(&N.mu);
	LOG("left");
}
