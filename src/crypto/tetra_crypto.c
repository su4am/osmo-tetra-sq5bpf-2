#include <talloc.h>
/* Cryptography related helper, key management and wrapper functions */
/*
 * Copyright (C) 2023 Midnight Blue B.V.
 *
 * Author: Wouter Bokslag <w.bokslag [ ] midnightblue [ ] nl>
 *
 * SPDX-License-Identifier: AGPL-3.0+
 *
 * NOTE: this has been patched from the original to support
 * 32bit TEA1 short key and interfacing with telive
 * Please don't bug the original authors about bugs resulting from these modifications
 * Jacek Lipkowski <sq5bpf@lipkowski.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 * See the COPYING file in the main directory for details.
 */


#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include <osmocom/core/utils.h>
#include <tetra_mac_pdu.h>
#include <phy/tetra_burst.h>

#include "tetra_crypto.h"
#include "tea1.h"
#include "tea2.h"
#include "tea3.h"
#include "taa1.h"

/* -----------------------------------------------------------------------
 * Per-channel keydebug log
 * Path: /tmp/keydebug_<TETRA_HACK_PORT>.log  (e.g. keydebug_7381.log)
 * Falls back to /tmp/keydebug_unknown.log if env var not set.
 * Opened lazily on first write so the env var is definitely set by then.
 * ----------------------------------------------------------------------- */
static FILE *_keydebug_fp = NULL;

static FILE *keydebug_fp(void)
{
	if (_keydebug_fp)
		return _keydebug_fp;
	char path[64];
	const char *port = getenv("TETRA_HACK_PORT");
	snprintf(path, sizeof(path), "/tmp/keydebug_%s.log", port ? port : "unknown");
	_keydebug_fp = fopen(path, "a");
	return _keydebug_fp;
}

/* Write diagnostic line to BOTH stderr (existing behaviour) and the
 * per-channel log file so tail -f /tmp/keydebug_7381.log works. */
#define KDEBUG(fmt, ...) do { \
	fprintf(stderr, fmt, ##__VA_ARGS__); \
	FILE *_kf = keydebug_fp(); \
	if (_kf) { fprintf(_kf, fmt, ##__VA_ARGS__); fflush(_kf); } \
} while(0)


struct tetra_crypto_database _tcdb, *tcdb = &_tcdb;

static const struct value_string tetra_key_types[] = {
	{ KEYTYPE_UNDEFINED,		"UNDEFINED" },
	{ KEYTYPE_CCK_SCK,		"CCK/SCK" },
	{ KEYTYPE_DCK,			"DCK" },
	{ KEYTYPE_MGCK,			"MGCK" },
	{ KEYTYPE_GCK,			"GCK" },
	{ KEYTYPE_SHORT32,		"SHORT32" },
	{ 0, NULL }
};

const char *tetra_get_key_type_name(enum tetra_key_type key_type)
{
	return get_value_string(tetra_key_types, key_type);
}

static const struct value_string tetra_ksg_types[] = {
	{ UNKNOWN,			"UNKNOWN" },
	{ KSG_TEA1,			"TEA1" },
	{ KSG_TEA2,			"TEA2" },
	{ KSG_TEA3,			"TEA3" },
	{ KSG_TEA4,			"TEA4" },
	{ KSG_TEA5,			"TEA5" },
	{ KSG_TEA6,			"TEA6" },
	{ KSG_TEA7,			"TEA7" },
	{ KSG_PROPRIETARY,		"PROPRIETARY" },
	{ 0, NULL }
};

const char *tetra_get_ksg_type_name(enum tetra_ksg_type ksg_type)
{
	if (ksg_type >= KSG_PROPRIETARY)
		return tetra_ksg_types[KSG_PROPRIETARY].str;
	else
		return get_value_string(tetra_ksg_types, ksg_type);
}

static const struct value_string tetra_security_classes[] = {
	{ NETWORK_CLASS_UNDEFINED,	"CLASS_UNDEFINED" },
	{ NETWORK_CLASS_1,		"CLASS_1" },
	{ NETWORK_CLASS_2,		"CLASS_2" },
	{ NETWORK_CLASS_3,		"CLASS_3" },
	{ 0, NULL }
};

const char *tetra_get_security_class_name(uint8_t pdut)
{
	return get_value_string(tetra_security_classes, pdut);
}

void tetra_crypto_state_init(struct tetra_crypto_state *tcs)
{
	/* Initialize network info fields to -1 to designate unknown */
	tcs->mnc = -1;
	tcs->mcc = -1;
	tcs->cck_id = -1;
	tcs->hn =  -1;
	tcs->la =  -1;
	tcs->cc =  -1;

	/* Initialize database key/network pointers to zero */
	tcs->cck = 0;
	tcs->network = 0;
}

void tetra_crypto_db_init(void)
{
	/* Initialize tetra_crypto_database */
	/* Free old arrays to prevent leak on repeated reloads (SIGHUP / IPC) */
	if (tcdb->keys) { talloc_free(tcdb->keys); tcdb->keys = NULL; }
	if (tcdb->nets) { talloc_free(tcdb->nets); tcdb->nets = NULL; }
	tcdb->num_keys = 0;
	tcdb->num_nets = 0;
	tcdb->keys = talloc_zero_array(NULL, struct tetra_key, TCDB_ALLOC_BLOCK_SIZE);
	tcdb->nets = talloc_zero_array(NULL, struct tetra_netinfo, TCDB_ALLOC_BLOCK_SIZE);

	if (!tcdb->keys || !tcdb->nets) {
		fprintf(stderr, "couldn't allocate memory for tetra_crypto_database\n");
		exit(1);
	}
}

char *dump_key(struct tetra_key *k)
{
	static char pbuf[1024];

	int c = snprintf(pbuf, sizeof(pbuf), "MCC %4d MNC %4d key_type %s",
		k->mcc, k->mnc, tetra_get_key_type_name(k->key_type));

	if (k->key_type & (KEYTYPE_DCK | KEYTYPE_MGCK))
		c += snprintf(pbuf + c, sizeof(pbuf) - c, " addr: %8d", k->addr);

	if ((k->key_type & (KEYTYPE_CCK_SCK))||(k->key_type & (KEYTYPE_SHORT32)))
		c += snprintf(pbuf + c, sizeof(pbuf) - c, " key_num: %4d", k->key_num);

	c += snprintf(pbuf + c, sizeof(pbuf) - c, ": ");
	for (int i = 0; i < 10; i++)
		snprintf(pbuf + c + 2*i, sizeof(pbuf)-c-2*i, "%02X", k->key[i]);

	return pbuf;
}

char *dump_network_info(struct tetra_netinfo *network)
{
	static char pbuf[1024];
	snprintf(pbuf, sizeof(pbuf), "MCC %4d MNC %4d ksg_type %d security_class %d", network->mcc, network->mnc, network->ksg_type, network->security_class);
	return pbuf;
}

uint32_t tea_build_iv(struct tetra_tdma_time *tm, uint16_t hn, uint8_t dir)
{
	assert(1 <= tm->tn  && tm->tn  <= 4);
	assert(1 <= tm->fn  && tm->fn  <= 18);
	assert(1 <= tm->mn  && tm->mn  <= 60);
	assert(0 <= tm->hn  && tm->hn  <= 0xFFFF);
	assert(0 <= dir && dir <= 1); // 0 = downlink, 1 = uplink
	return ((tm->tn - 1) | (tm->fn << 2) | (tm->mn << 7) | ((hn & 0x7FFF) << 13) | (dir << 28));
}

static bool generate_keystream(struct tetra_crypto_state *tcs, struct tetra_key *key, struct tetra_tdma_time *t, int num_bits, uint8_t *ks_out)
{
	if (!key) {
		return false;
	}
	/* Construct IV and prepare buf for bytewise keystream */
	int num_bytes = (num_bits + 7) / 8;
	uint8_t ks_bytes[num_bytes];
	uint32_t iv = tea_build_iv(t, tcs->hn, 0);

	/* Compute ECK from net info and CK */
	if (tcs->cn < 0 || tcs->la < 0 || tcs->cc < 0)
		/* Missing data for TB5 */
		return false;

	uint8_t eck[10];
	uint8_t cn[2] = {(tcs->cn >> 8) & 0xFF, tcs->cn & 0xFF};
	uint8_t la[2] = {(tcs->la >> 8) & 0xFF, tcs->la & 0xFF};
	uint8_t cc[1] = {tcs->cc & 0xFF};
	tb5(cn, la, cc, key->key, eck);

	/* Generate keystream with required KSG */
	KDEBUG("[KSG] ssi=%u ksg=%d key_type=%d\n", tcs->ssi, key->network_info->ksg_type, key->key_type);
	switch (key->network_info->ksg_type) {
	case KSG_TEA1:
		if (key->key_type==KEYTYPE_SHORT32) {
			uint32_t short_key=(key->key[0]<<24)+(key->key[1]<<16)+(key->key[2]<<8)+key->key[3];
			KDEBUG("SQ5BPF: short key %8.8x\n",short_key);
		tea1(iv, eck, num_bytes, ks_bytes,short_key);
		} else {
		tea1(iv, eck, num_bytes, ks_bytes,0);
		}
		break;

	case KSG_TEA2:
		tea2(iv, eck, num_bytes, ks_bytes);
		break;

	case KSG_TEA3:
		tea3(iv, eck, num_bytes, ks_bytes);
			break;

	default:
		fprintf(stderr, "tetra_crypto: KSG type %d not supported\n", key->network_info->ksg_type);
		return false;
	}

	/* Expand keystream bytes into ubit format */
	for (int i = 0; i < num_bits; i++)
		ks_out[i] = (ks_bytes[i / 8] >> (7-(i % 8))) & 1;

	return true;
}

bool decrypt_identity(struct tetra_crypto_state *tcs, struct tetra_addr *addr)
{
	/* TODO FIXME implement TA61 decryption */
	return false;
}

bool decrypt_mac_element(struct tetra_crypto_state *tcs, struct tetra_tmvsap_prim *tmvp, struct tetra_key *key, int l1_len, int tmpdu_offset)
{
	if (!key || l1_len - tmpdu_offset <= 0)
		return false;

	if (tcs->cn < 0 || tcs->la < 0 || tcs->cc < 0) {
		printf("tetra_crypto: can't compute TB5 due to incomplete network info (carr %d la %d cc %d)\n",
			tcs->cn, tcs->la, tcs->cc);
		return false;
	}

	struct tetra_tdma_time *tdma_time = &tmvp->u.unitdata.tdma_time;

	/* Compute keystream offset to apply */
	/* TODO FIXME maybe we can rework channel type setting in lower mac, and
	   avoid using TETRA_LC_UNKNOWN below */
	uint32_t ks_skip_bits = 0;
	if (tmvp->u.unitdata.blk_num == BLK_2 && (
			tmvp->u.unitdata.lchan == TETRA_LC_SCH_HD ||
			tmvp->u.unitdata.lchan == TETRA_LC_UNKNOWN)) {
		ks_skip_bits = 216;
		printf("tetra_crypto: 2nd half slot; skipping bits\n");
	}

	/* Generate keystream */
	struct msgb *msg = tmvp->oph.msg;
	int ct_len = l1_len - tmpdu_offset;
	int ks_num_bits = ks_skip_bits + ct_len;
	uint8_t *ct_start = msg->l1h + tmpdu_offset;
	uint8_t ks[ks_num_bits];
	if (!generate_keystream(tcs, key, tdma_time, ks_num_bits, ks))
		return false;

	/* Apply keystream */
	for (int i = 0; i < ct_len; i++)
		ct_start[i] = ct_start[i] ^ ks[i + ks_skip_bits];

	KDEBUG("tetra_crypto: addr %8d -> key %4d, time %5d/%s, tmpdu offset %d, decrypting %d bits\n",
		key->addr, key->index, tcs->hn, tetra_tdma_time_dump(tdma_time), tmpdu_offset, ct_len);

	return true;
}

bool get_voice_keystream(struct tetra_crypto_state *tcs, struct tetra_tdma_time *tdma_time, uint8_t *ks,int ks_num_bits)
{
	if (tcs->cn < 0 || tcs->la < 0 || tcs->cc < 0)
		return false;

	/* Pass 0: SSI-specific cracked keys — addr is the unique identifier, no CCK version needed */
	for (int i = 0; i < tcdb->num_keys; i++) {
		struct tetra_key *key = &tcdb->keys[i];
		if (key->addr == 0) continue;                                       /* skip broadcast */
		if (key->addr != (uint32_t)tcs->ssi) continue;                     /* wrong SSI */
		if (key->key_type != KEYTYPE_CCK_SCK && key->key_type != KEYTYPE_SHORT32) continue;
		if (generate_keystream(tcs, key, tdma_time, ks_num_bits, ks)) return true;
	}

	/* One-time alert: SSI active on air with no individual key in keyfile */
	if (tcs->ssi > 0) {
		static uint32_t _nokey_seen[512];
		static int      _nokey_cnt = 0;
		int _found = 0;
		for (int _k = 0; _k < _nokey_cnt; _k++)
			if (_nokey_seen[_k] == (uint32_t)tcs->ssi) { _found = 1; break; }
		if (!_found) {
			if (_nokey_cnt < 512)
				_nokey_seen[_nokey_cnt++] = (uint32_t)tcs->ssi;
			KDEBUG("[NOKEY] SSI %u active on air -- no individual key in keyfile, GPU crack needed\n",
				(uint32_t)tcs->ssi);
			fflush(stderr);
			/* no_key_alert.txt stays SHARED — Gpu_recover.py monitors one file for all channels */
			FILE *_af = fopen("/tmp/no_key_alert.txt", "a");
			if (_af) {
				fprintf(_af, "%u\n", (uint32_t)tcs->ssi);
				fclose(_af);
			}
		}
	}

	/* Pass 1: cell-specific broadcast key from cell_keys.txt (CN+LA+CC match) */
	{
		const char *_ck_path = getenv("TETRA_CELL_KEYS");
		FILE *_ck = _ck_path ? fopen(_ck_path,"r") : NULL;
		if (_ck) {
			int _cn,_la,_cc; char _key[32];
			while(fscanf(_ck,"%d %d %d %s",&_cn,&_la,&_cc,_key)==4) {
				if (_cn==tcs->cn && _la==tcs->la && _cc==tcs->cc) {
					for (int i=0;i<tcdb->num_keys;i++) {
						struct tetra_key *key=&tcdb->keys[i];
						char kh[16]; snprintf(kh,16,"%08X",
							(key->key[0]<<24)|(key->key[1]<<16)|(key->key[2]<<8)|key->key[3]);
						if (strcasecmp(kh,_key)==0) {
							if (generate_keystream(tcs,key,tdma_time,ks_num_bits,ks)) {
								fclose(_ck); return true;
							}
						}
					}
				}
			}
			fclose(_ck);
		}
	}
	/* Pass 2: broadcast keys in file order (fallback) */
	for (int pass = 0; pass < 3; pass++) {
		for (int i = 0; i < tcdb->num_keys; i++) {
			struct tetra_key *key = &tcdb->keys[i];
			/* pass=0: require CCK_ID match; pass=1 (broadcast fallback): MCC+MNC only --
			 * CCK may have rotated since key was captured, treat broadcast as universal */
			if (key->mcc != tcs->mcc || key->mnc != tcs->mnc)
				continue;
			if (pass == 0 && key->key_num != tcs->cck_id)
				continue;
			if (key->key_type != KEYTYPE_CCK_SCK && key->key_type != KEYTYPE_SHORT32)
				continue;
			if (pass <= 1 && key->addr == 0) continue; /* skip broadcast in pass 0,1 */
			if (pass <= 1 && key->addr != tcs->ssi) continue; /* wrong SSI in pass 0,1 */
			if (pass == 2 && key->addr != 0) continue; /* skip SSI-specific in pass 2 */
			if (generate_keystream(tcs, key, tdma_time, ks_num_bits, ks))
				return true;
		}
	}
	return false;
}

bool decrypt_voice_timeslot(struct tetra_crypto_state *tcs, struct tetra_tdma_time *tdma_time, int16_t *type1_block)
{
	/* TODO FIXME implement proper key selection for voice blocks */
	struct tetra_key *key = tcs->cck;
	if (!key)
		return false;

	if (tcs->cn < 0 || tcs->la < 0 || tcs->cc < 0) {
		printf("tetra_crypto: can't compute TB5 due to incomplete network info (carr %d la %d cc %d)\n",
			tcs->cn, tcs->la, tcs->cc);
		return false;
	}

	/* Generate keystream */
	int ks_num_bits = 137*2; // two half slots of voice
	uint8_t ks[ks_num_bits];
	if (!generate_keystream(tcs, key, tdma_time, ks_num_bits, ks))
		return false;

	/* Apply keystream */
	for (int i = 0; i < 137; i++) {
		type1_block[i + 1] = type1_block[i + 1] ^ ks[i];
		type1_block[i + 139] = type1_block[i + 139] ^ ks[i + 137];
	}

	KDEBUG("tetra_crypto: addr %8d -> key %4d, time %5d/%s, decrypted voice\n",
		key->addr, key->index, tcs->hn, tetra_tdma_time_dump(tdma_time));
	return true;
}

int load_keystore(char *tetra_keyfile)
{
	/* Keystore file:
	 * Each line contains network or key definition.
	 * Lines starting with # are ignored as comments.
	 *
	 *   network mcc 123 mnc 456 ksg_type 1 security_class 2
	 *   - ksg_type: decimal, see enum tetra_ksg_type
	 *   - security_class: 2 for SCK, 3 for CCK+DCK
	 *
	 *   key mcc 123 mnc 456 addr 00000000 key_type 1 key_num 002 key 1234deadbeefcafebabe
	 *   - addr: decimal, only relevant for DCK/MGCK/GCK, also, currently unimplemented
	 *   - key_type: 1 CCK/SCK, 2 DCK, 4 MGCK, 8 GCK, 16 SHORT32 TEA1 key
	 *   - key_num: SCK_VN or group key number depending on type, currently unimplemented
	 *   - key: 80-bit key hex string
	 *
	 *   NOTE: for the short 32bit key pad the key with zeroes --sq5bpf
	 */

	int i, c;
	char buf[1000]; // max line len
	FILE *fp;

	tetra_crypto_db_init();

	fp = fopen(tetra_keyfile, "r");
	if (!fp) {
		printf("tetra_crypto: cannot read keyfile\n");
		exit(1);
	}

	while (fgets(buf, sizeof(buf), fp)) {

		if (strlen(buf) <= 1 || buf[0] == '#') {
			/* Commented/empty line */
			continue;

		} else if (!strncmp(buf, "network ", 8)) {

			/* Network definition */
			i = tcdb->num_nets;
			if (i > 0 && (i % TCDB_ALLOC_BLOCK_SIZE == 0))
				tcdb->nets = talloc_realloc(NULL, tcdb->nets, struct tetra_netinfo, i + TCDB_ALLOC_BLOCK_SIZE);

			c = sscanf(buf, "network mcc %d mnc %d ksg_type %d security_class %d\n",
				&tcdb->nets[i].mcc, &tcdb->nets[i].mnc,
				(uint32_t *) &tcdb->nets[i].ksg_type,
				(uint32_t *) &tcdb->nets[i].security_class);

			if (c != 4) {
				printf("tetra_crypto: Failed to parse network info element %d [%s] (%d)\n", i, buf, c);
				exit(1);
			}
			printf("tetra_crypto: Loaded MNC [%s]\n", dump_network_info(&tcdb->nets[i]));
			tcdb->num_nets++;

		} else if (!strncmp(buf, "key ", 4)) {

			/* Key definition */
			i = tcdb->num_keys;
			if (i > 0 && (i % TCDB_ALLOC_BLOCK_SIZE == 0))
				tcdb->keys = talloc_realloc(NULL, tcdb->keys, struct tetra_key, i + TCDB_ALLOC_BLOCK_SIZE);

			c = sscanf(buf, "key mcc %d mnc %d addr %d key_type %d key_num %d key %02X%02X%02X%02X%02X%02X%02X%02X%02X%02X\n",
				&tcdb->keys[i].mcc, &tcdb->keys[i].mnc, &tcdb->keys[i].addr,
				(uint32_t *) &tcdb->keys[i].key_type, &tcdb->keys[i].key_num,
				(uint32_t *) &tcdb->keys[i].key[0], (uint32_t *) &tcdb->keys[i].key[1],
				(uint32_t *) &tcdb->keys[i].key[2], (uint32_t *) &tcdb->keys[i].key[3],
				(uint32_t *) &tcdb->keys[i].key[4], (uint32_t *) &tcdb->keys[i].key[5],
				(uint32_t *) &tcdb->keys[i].key[6], (uint32_t *) &tcdb->keys[i].key[7],
				(uint32_t *) &tcdb->keys[i].key[8], (uint32_t *) &tcdb->keys[i].key[9]);
			tcdb->keys[i].index = i;
			if (c != 15) {
				printf("tetra_crypto: Failed to parse key %d [%s] (%d)\n", i, buf, c);
				exit(1);
			}
			printf("tetra_crypto: Loaded key [%s]\n", dump_key(&tcdb->keys[i]));
			tcdb->num_keys++;

		} else {
			printf("tetra_crypto: Could not parse line: %s\n", buf);
			exit(1);
		}
	}

	/* Check network info available for each key and set ptrs for convenience */
	for (i = 0; i < tcdb->num_keys; i++) {
		struct tetra_netinfo *network_info_ptr = get_network_info(tcdb->keys[i].mcc, tcdb->keys[i].mnc);
		if (!network_info_ptr) {
			printf("tetra_crypto: Required network info is missing for %4d", tcdb->keys[i].mnc);
			exit(1);
		}
		tcdb->keys[i].network_info = network_info_ptr;
	}

	fclose(fp);
	return 0;
}

struct tetra_key *get_key_by_addr(struct tetra_crypto_state *tcs, int addr, enum tetra_key_type key_type)
{
	        char tmpstr[1380];
        sprintf(tmpstr,"TETMON_begin FUNC:CRYPTO_GET_KEY_BY_ADDR RX:%i ADDR:%i KEY_TYPE:%i TETMON_end",tetra_hack_rxid,addr,key_type);
        sendto(tetra_hack_live_socket, (char *)&tmpstr, 128, 0, (struct sockaddr *)&tetra_hack_live_sockaddr, tetra_hack_socklen);


	for (int i = 0; i < tcdb->num_keys; i++) {
		struct tetra_key *key = &tcdb->keys[i];
		if (key->mnc == tcs->mnc &&
				key->mcc == tcs->mcc &&
				key->addr == addr &&
				(key->key_type & key_type)) {
			return key;
		}
	}
	return 0;
}

struct tetra_key *get_ksg_key(struct tetra_crypto_state *tcs, int addr)
{
	/* TETRA standard part 7 Clause 6.2:
	--------------------------------------------
			Auth	Encr	GCK	DCK
	Class 1:	?	-	-	-
	Class 2:	?	+	?	-
	Class 3:	+	+	?	+
	--------------------------------------------
	*/
        char tmpstr[1380];
        sprintf(tmpstr,"TETMON_begin FUNC:GET_KSG_KEY RX:%i ADDR:%i TETMON_end",tetra_hack_rxid,addr);
        sendto(tetra_hack_live_socket, (char *)&tmpstr, 128, 0, (struct sockaddr *)&tetra_hack_live_sockaddr, tetra_hack_socklen);

	if (!tcs->network)
		/* No tetra_netinfo from the db set for this network */
		return 0;

	/* FIXME: add support for ISSI/GSSI range definitions and GCK bindings */
	/* FIXME: add support for ISSI-bound DCK keys in class 3 networks */

	return tcs->cck;
}

void update_current_network(struct tetra_crypto_state *tcs, int mcc, int mnc)
{
	/* Update globals */
	tcs->mcc = mcc;
	tcs->mnc = mnc;

	/* Network changed, update reference to current network */
	tcs->network = 0;
	for (int i = 0; i < tcdb->num_nets; i++) {
		struct tetra_netinfo *network = &tcdb->nets[i];
		if (network->mnc == tcs->mnc && network->mcc == tcs->mcc) {
			tcs->network = network;
			break;
		}
	}

	/* (Try to) select new CCK/SCK */
	update_current_cck(tcs);
}

void update_current_cck(struct tetra_crypto_state *tcs)
{
	KDEBUG("\ntetra_crypto: update_current_cck invoked cck %d mcc %d mnc %d\n", tcs->cck_id, tcs->mcc, tcs->mnc);
	tcs->cck = 0;

	for (int i = 0; i < tcdb->num_keys; i++) {
		struct tetra_key *key = &tcdb->keys[i];
		/* TODO FIXME consider selecting CCK or SCK key type based on network config */
		if (key->mcc == tcs->mcc && key->mnc == tcs->mnc && key->key_num == tcs->cck_id) {
			if ((key->key_type == KEYTYPE_CCK_SCK)||(key->key_type == KEYTYPE_SHORT32)) {
				tcs->cck = key;
				KDEBUG("tetra_crypto: Set new current_cck %d (type: full)\n", i);
				break;
			}
		}
	}
}

struct tetra_netinfo *get_network_info(int mcc, int mnc)
{
	for (int i = 0; i < tcdb->num_nets; i++) {
		if (tcdb->nets[i].mcc == mcc && tcdb->nets[i].mnc == mnc)
			return &tcdb->nets[i];
	}
	return 0;
}
