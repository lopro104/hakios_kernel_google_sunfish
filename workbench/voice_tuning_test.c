/* voice_tuning_test: the driver's reader of fw/voice-tx.hvt (cut out of sm7150_adsp.c by run.sh) on whole, cut and damaged files. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VOICE_PAGE_SIZE 0x1000
#define VOICE_PAGE_ADDRESS 0x1a0010000ull
#define APR_PAYLOAD_MAX 200
#define APR_BASIC_RESULT 0x000110E8u
#define APR_SVC_CORE 3
#define APR_SVC_CVP 11
#define AVCS_REGISTER_TOPOLOGIES 0x00012923u
#define AVCS_MAP 0x00012924u
#define VOICE_SET_PARAM_V3 0x00013245u
#define say(...) ((void)0)
static struct { uint32_t last_opcode, last_words[8]; } apr;
static struct { uint16_t cvp; } voice;
static char voice_said[1536];
static uint32_t voice_rate = 8000, sent;
static uint8_t *voice_page, *file; static uint64_t file_size;
const uint8_t *hakios_image_file(const char *d, const char *n, uint64_t *size, int *disk) { (void)d; (void)n; (void)disk; *size = file_size; return file; }
static void voice_note(const char *w, bool a) { (void)w; (void)a; }
static bool apr_call(uint8_t s, uint16_t p, uint32_t op, const void *payload, uint16_t len)
{ uint32_t x = 0; (void)s; (void)p; assert(len <= APR_PAYLOAD_MAX); for (int i = 0; i < len; i++) x += ((const uint8_t *)payload)[i];
  sent++; apr.last_opcode = op == AVCS_MAP ? 0x12925 : APR_BASIC_RESULT; apr.last_words[0] = 1; apr.last_words[1] = 0; return x != 1; }
static bool voice_do(const char *w, uint8_t s, uint16_t p, uint32_t op, const void *d, uint16_t l, uint16_t *h) { (void)w; (void)h; return apr_call(s, p, op, d, l); }
#include "voice_tuning.inc"

static uint8_t *good; static uint32_t good_size;
static uint32_t once(void)
{ memset(&tuning, 0, sizeof(tuning)); voice_said[0] = 0; sent = 0; if (tuning_there()) { (void)tuning_register(); tuning_apply(false); tuning_apply(true); } return sent; }
static void word(uint32_t v) { memcpy(good + good_size, &v, 4); good_size += 4; }
int main(void)
{
	good = calloc(1, 8192); voice_page = malloc(VOICE_PAGE_SIZE);
	memcpy(good, "HVT1", 4); good_size = 4; word(0x10000003); word(396); word(1); good_size += 392; word(4);
	for (uint32_t i = 0; i < 4; i++) { word(i >> 1); word(i & 1 ? 16000 : 8000); word(5); for (uint32_t k = 0; k < 5; k++) { word(0x10f31); word(0); word(0x10eb0 + k); word(k * 37); good_size += (k * 37 + 3) & ~3u; } }
	file = malloc(good_size); memcpy(file, good, file_size = good_size); assert(once() == 12); free(file);
	for (uint32_t n = 0; n < good_size; n++) { file = malloc(n ? n : 1); memcpy(file, good, file_size = n); (void)once(); free(file); }
	srand(1);
	for (int t = 0; t < 200000; t++) { file = malloc(good_size); memcpy(file, good, file_size = good_size);
		for (int k = rand() % 4; k >= 0; k--) { uint32_t v = rand() & 1 ? (uint32_t)rand() * 3u : (uint32_t)rand() % 5000; memcpy(file + 4 * (rand() % (good_size / 4)), &v, 4); }
		(void)once(); free(file); }
	printf("voice_tuning_test: ok\n"); return 0;
}
