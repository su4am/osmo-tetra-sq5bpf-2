/* TETRA lower MAC layer main routine, between TP-SAP and TMV-SAP */

/* (C) 2011 by Harald Welte <laforge@gnumonks.org>
 * All Rights Reserved
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <linux/limits.h>

#include <osmocom/core/utils.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/talloc.h>

#include <tetra_common.h>
#include <tetra_tdma.h>
#include <phy/tetra_burst.h>
#include <phy/tetra_burst_sync.h>
#include <lower_mac/crc_simple.h>
#include <lower_mac/tetra_scramb.h>
#include <lower_mac/tetra_interleave.h>
#include <lower_mac/tetra_conv_enc.h>
#include <tetra_prim.h>
#include "tetra_upper_mac.h"
#include <lower_mac/viterbi.h>
#include <crypto/tetra_crypto.h>

/*sq5bpf*/
#include<time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>

struct tetra_blk_param {
	const char *name;
	uint16_t type345_bits;
	uint16_t type2_bits;
	uint16_t type1_bits;
	uint16_t interleave_a;
	uint8_t have_crc16;
};

/* try to aggregate all of the magic numbers somewhere central */
static const struct tetra_blk_param tetra_blk_param[] = {
	[TPSAP_T_SB1] = {
		.name		= "SB1",
		.type345_bits	= 120,
		.type2_bits	= 80,
		.type1_bits	= 60,
		.interleave_a	= 11,
		.have_crc16	= 1,
	},
	[TPSAP_T_SB2] = {
		.name		= "SB2",
		.type345_bits	= 216,
		.type2_bits	= 144,
		.type1_bits	= 124,
		.interleave_a	= 101,
		.have_crc16	= 1,
	},
	[TPSAP_T_NDB] = {
		.name		= "NDB",
		.type345_bits	= 216,
		.type2_bits	= 144,
		.type1_bits	= 124,
		.interleave_a	= 101,
		.have_crc16	= 1,
	},
	[TPSAP_T_SCH_HU] = {
		.name		= "SCH/HU",
		.type345_bits	= 168,
		.type2_bits	= 112,
		.type1_bits	= 92,
		.interleave_a	= 13,
		.have_crc16	= 1,
	},
	[TPSAP_T_SCH_F] = {
		.name		= "SCH/F",
		.type345_bits	= 432,
		.type2_bits	= 288,
		.type1_bits	= 268,
		.interleave_a	= 103,
		.have_crc16	= 1,
	},
	[TPSAP_T_BBK] = {
		.name		= "BBK",
		.type345_bits	= 30,
		.type2_bits	= 30,
		.type1_bits	= 14,
	},
};

struct tetra_cell_data {
	uint16_t mcc;
	uint16_t mnc;
	uint8_t colour_code;
	struct tetra_tdma_time time;

	uint32_t scramb_init;
};

static struct tetra_cell_data _tcd, *tcd = &_tcd;

int is_bsch(struct tetra_tdma_time *tm)
{
	if (tm->fn == 18 && tm->tn == 4 - ((tm->mn+1)%4))
		return 1;
	return 0;
}

int is_bnch(struct tetra_tdma_time *tm)
{
	if (tm->fn == 18 && tm->tn == 4 - ((tm->mn+3)%4))
		return 1;
	return 0;
}

struct tetra_tmvsap_prim *tmvsap_prim_alloc(uint16_t prim, uint8_t op)
{
	struct tetra_tmvsap_prim *ttp;

	ttp = talloc_zero(NULL, struct tetra_tmvsap_prim);
	ttp->oph.msg = msgb_alloc(412, "tmvsap_prim");
	ttp->oph.sap = TETRA_SAP_TMV;
	ttp->oph.primitive = prim;
	ttp->oph.operation = op;

	return ttp;
}

/* incoming TP-SAP UNITDATA.ind  from PHY into lower MAC */
void tp_sap_udata_ind(enum tp_sap_data_type type, int blk_num, const uint8_t *bits, unsigned int len, void *priv)
{
	/* various intermediary buffers */
	uint8_t type4[512];
	uint8_t type3dp[512*4];
	uint8_t type3[512];
	uint8_t type2[512];
	int decrypted=0;

	const struct tetra_blk_param *tbp = &tetra_blk_param[type];
	struct tetra_mac_state *tms = priv;
	struct tetra_crypto_state *tcs = tms->tcs;
	const char *time_str;

	/* TMV-SAP.UNITDATA.ind primitive which we will send to the upper MAC */
	struct tetra_tmvsap_prim *ttp;
	struct tmv_unitdata_param *tup;

	struct msgb *msg;

        unsigned char tmpstr[4096+20];

        tetra_hack_packet_counter++;
        tetra_hack_packet_counter=tetra_hack_packet_counter%65536;


	ttp = tmvsap_prim_alloc(PRIM_TMV_UNITDATA, PRIM_OP_INDICATION);
	tup = &ttp->u.unitdata;
	msg = ttp->oph.msg;

	/* update the cell time */
	memcpy(&tcd->time, &t_phy_state.time, sizeof(tcd->time));
	time_str = tetra_tdma_time_dump(&tcd->time);

	if (type == TPSAP_T_SB2 && is_bnch(&tcd->time)) {
		tup->lchan = TETRA_LC_BNCH;
		printf("BNCH FOLLOWS\n");
	}

	DEBUGP("%s %s type5: %s\n", tbp->name, tetra_tdma_time_dump(&tcd->time),
		osmo_ubit_dump(bits, tbp->type345_bits));

	/* De-scramble, pay special attention to SB1 pre-defined scrambling */
	memcpy(type4, bits, tbp->type345_bits);
	if (type == TPSAP_T_SB1) {
		tetra_scramb_bits(SCRAMB_INIT, type4, tbp->type345_bits);
		tup->scrambling_code = SCRAMB_INIT;
	} else {
		tetra_scramb_bits(tcd->scramb_init, type4, tbp->type345_bits);
		tup->scrambling_code = tcd->scramb_init;
	}

	DEBUGP("%s %s type4: %s\n", tbp->name, time_str,
		osmo_ubit_dump(type4, tbp->type345_bits));

	/* Handle block 1 slot stealing, see clause 19.4.4 */
	/* Block 1 is stolen if AACH says slot is traffic and burst used training sequence 1 */
	/* Block 2 is stolen if indicated in stolen block 1 resource len (-2) */
	if (tms->cur_burst.is_traffic && type == TPSAP_T_NDB && blk_num == BLK_1)
		tms->cur_burst.blk1_stolen = true;



	if (tbp->interleave_a) {
		/* Run block deinterleaving: type-3 bits */
		block_deinterleave(tbp->type345_bits, tbp->interleave_a, type4, type3);
		DEBUGP("%s %s type3: %s\n", tbp->name, time_str,
			osmo_ubit_dump(type3, tbp->type345_bits));
		/* De-puncture */
		memset(type3dp, 0xff, sizeof(type3dp));
		tetra_rcpc_depunct(TETRA_RCPC_PUNCT_2_3, type3, tbp->type345_bits, type3dp);
		DEBUGP("%s %s type3dp: %s\n", tbp->name, time_str,
			osmo_ubit_dump(type3dp, tbp->type2_bits*4));
		viterbi_dec_sb1_wrapper(type3dp, type2, tbp->type2_bits);
		DEBUGP("%s %s type2: %s\n", tbp->name, time_str,
			osmo_ubit_dump(type2, tbp->type2_bits));
	}

	if (tbp->have_crc16) {
		uint16_t crc = crc16_ccitt_bits(type2, tbp->type1_bits+16);
		printf("CRC COMP: 0x%04x ", crc);
		if (crc == TETRA_CRC_OK) {
			printf("OK\n");
			tup->crc_ok = 1;
			printf("%s %s type1: %s\n", tbp->name, time_str,
					osmo_ubit_dump(type2, tbp->type1_bits));
		} else
			printf("WRONG\n");
	} else if (type == TPSAP_T_BBK) {
		/* FIXME: RM3014-decode */
		tup->crc_ok = 1;
		memcpy(type2, type4, tbp->type2_bits);
		DEBUGP("%s %s type1: %s\n", tbp->name, time_str,
			osmo_ubit_dump(type2, tbp->type1_bits));
	}

	/* Set whether BLK1 or BLK2 in downlink burst (or 0 if not applicable) */
	tup->blk_num = blk_num;

	msg->l1h = msgb_put(msg, tbp->type1_bits);
	memcpy(msg->l1h, type2, tbp->type1_bits);

	switch (type) {
	case TPSAP_T_SB1:
		printf("TMB-SAP SYNC CC %s(0x%02x) ", osmo_ubit_dump(type2+4, 6), bits_to_uint(type2+4, 6));
		printf("TN %s(%u) ", osmo_ubit_dump(type2+10, 2), bits_to_uint(type2+10, 2) + 1);
		printf("FN %s(%2u) ", osmo_ubit_dump(type2+12, 5), bits_to_uint(type2+12, 5));
		printf("MN %s(%2u) ", osmo_ubit_dump(type2+17, 6), bits_to_uint(type2+17, 6));
		printf("MCC %s(%u) ", osmo_ubit_dump(type2+31, 10), bits_to_uint(type2+31, 10));
		printf("MNC %s(%u)\n", osmo_ubit_dump(type2+41, 14), bits_to_uint(type2+41, 14));
		/* obtain information from SYNC PDU */
		if (tup->crc_ok) {
			tcd->colour_code = bits_to_uint(type2+4, 6);
			tcd->time.tn = bits_to_uint(type2+10, 2) + 1;
			tcd->time.fn = bits_to_uint(type2+12, 5);
			tcd->time.mn = bits_to_uint(type2+17, 6);
			tcd->mcc = bits_to_uint(type2+31, 10);
			tcd->mnc = bits_to_uint(type2+41, 14);
			/* compute the scrambling code for the current cell */
			tcd->scramb_init = tetra_scramb_get_init(tcd->mcc, tcd->mnc, tcd->colour_code);
		}
		/* update the PHY layer time */
		memcpy(&t_phy_state.time, &tcd->time, sizeof(t_phy_state.time));
		tup->lchan = TETRA_LC_BSCH;

		/* Update colour code and network info for crypto IV generation */
		tcs->cc = tcd->colour_code;
		if (tcs->mcc != tcd->mcc || tcs->mnc != tcd->mnc)
			update_current_network(tcs, tcd->mcc, tcd->mnc);

                      /* send bursts for further processing --sq5bpf */
                        snprintf(tmpstr,sizeof(tmpstr)-1,"TETMON_begin FUNC:NETINFO1 CCODE:%2.2x MCC:%4.4x MNC:%4.4x DLF:%i ULF:%i LA:%u CRYPT:%i RX:%i TETMON_end",tcd->colour_code,tcd->mcc,tcd->mnc,tetra_hack_dl_freq,tetra_hack_ul_freq,tetra_hack_la,tetra_hack_encoption,tetra_hack_rxid);
                        //sendto(tetra_hack_live_socket, (char *)&tmpstr, strlen(tmpstr), 0, (struct sockaddr *)&tetra_hack_live_sockaddr, tetra_hack_socklen);
                        sendto(tetra_hack_live_socket, (char *)&tmpstr, 128, 0, (struct sockaddr *)&tetra_hack_live_sockaddr, tetra_hack_socklen);
                        if (tetra_hack_live_socket2) sendto(tetra_hack_live_socket2, (char *)&tmpstr, 128, 0, (struct sockaddr *)&tetra_hack_live_sockaddr2, tetra_hack_socklen);

                        if ( (tetra_hack_packet_counter%64)==0) send_encinfo(1); /* send an ENCINFO1 message once in a while */


		break;
	case TPSAP_T_SB2:
	case TPSAP_T_NDB:
		/* FIXME: do something */
		break;
	case TPSAP_T_BBK:
		tup->lchan = TETRA_LC_AACH;
		break;
	case TPSAP_T_SCH_F:
		tup->lchan = TETRA_LC_SCH_F;
		break;
	default:
		/* FIXME: do something */
		break;
	}

	/* If this is a traffic channel, dump. */
	if (tms->cur_burst.is_traffic && type == TPSAP_T_SCH_F) { /* Only write SCH/F voice frames */
		char fname[PATH_MAX];
		int16_t block[690];
		FILE *f;
		int i;


		/* Generate a block */
		memset(block, 0x00, sizeof(int16_t) * 690);
		for (i = 0; i < 6; i++)
			block[115*i] = 0x6b21 + i;

		for (i = 0; i < 114; i++)
			block[1+i] = type4[i] ? -127 : 127;

		for (i = 0; i < 114; i++)
			block[116+i] = type4[114+i] ? -127 : 127;

		for (i = 0; i < 114; i++)
			block[231+i] = type4[228+i] ? -127 : 127;

		for (i = 0; i < 90; i++)
			block[346+i] = type4[342+i] ? -127 : 127;

		/* patch keystream into unused fifth block into the lower nibbles --sq5bpf */
		/* this requires a patched tetra codec from here: https://github.com/sq5bpf/install-tetra-codec */
		int ks_num_bits=2*137;
		uint8_t ks[ks_num_bits];
		/* Use encryption mode from call_recorder (telive D-SETUP ENCR field) */
		/* Only decrypt if current call is encrypted */
		{ int _si=tms->cur_burst.is_traffic;
		  tcs->ssi = (_si>0&&_si<64&&tms->ssi_idx[_si]>0) ? tms->ssi_idx[_si] : tms->ssi;
		  fprintf(stderr,"[VFRAME] si=%d ssi_idx=%u tcs_ssi=%u\n",_si,(_si>0&&_si<64)?(unsigned)tms->ssi_idx[_si]:0u,(unsigned)tcs->ssi); }
		int _pdu_type=(type4[0]<<1)|type4[1]; /* MAC PDU type: 3=Type-3 voice, others=null/fill */
		int _burst_encr=(_pdu_type==3)?((type4[2]<<1)|type4[3]):tms->voice_encr; /* ENCR only valid in Type-3 PDUs */
		{ int _idx=tms->cur_burst.is_traffic;
		  if (_idx>0&&_idx<64&&_burst_encr>0) tms->voice_encr_idx[_idx]=_burst_encr;
		  int _ie=_burst_encr?((_idx>0&&_idx<64)?tms->voice_encr_idx[_idx]:tms->voice_encr):0;
		  fprintf(stderr,"[VFRAME] idx=%d ie=%d encr=%d ssi=%u\n",_idx,_ie,_burst_encr,(unsigned)tcs->ssi);
		  if ((_idx>0&&_idx<64?tms->voice_encr_idx[_idx]:tms->voice_encr)==0) {
			/* ENCR:0 - zero keystream block, do NOT set decrypted (goes to 7380 only) */
			int _zi; for(_zi=461;_zi<461+69;_zi++) block[_zi]=0;
		  } else if (get_voice_keystream(tcs,&tcd->time,ks,ks_num_bits)) {
			uint16_t a;
			int l=461;
			a=0;
			for (i=0;i<ks_num_bits;i++) {
				if (i%4==0) {
					if (i) {
						block[l]=a;
						l++;
					}
					a=0;
				}
				a=a<<1;
				if (ks[i])  a|=1;
			}
			a=a<<2; /* ks_num_bits is not divisable by 4 so we fudge it --sq5bpf */
			block[l]=a;

			decrypted=1;
		  } else {
			fprintf(stderr,"[VFRAME] NO_KEY si=%d ssi=%u\n",_idx,(unsigned)tcs->ssi);
		  } }

			/* for debugging, change the if(0) to whatever you want to dump --sq5bpf */
			if (0) {
			char gg[4096];
			sprintf(gg,"*** keystream:\n");
			for (i=0;i<ks_num_bits;i++) {
				char f[32];

				if (i%16==0) {
					if (i) strcat(gg,"\n");
					sprintf(f,"%3i 0x%3.3x:  ",i,i);
					strcat(gg,f);
				}
				sprintf(f," %x",ks[i]);
				strcat(gg,f);
			}
			strcat(gg,"\n\n\n");
			fprintf(stderr,"%s",gg);
			}
		/* dumpdir still inside is_traffic */
		if (tms->dumpdir) {
		/* Open per-call file based on active SSI from call_recorder */
		{
			static int cur_ssi = 0;
			static int cur_encr = 0;
			static int cur_callid = 0;
			static int cur_idx = 0;
			/* Read every frame for fast response to call changes */
			{
				FILE *sf = fopen("/tmp/current_call.txt", "r");
				if (sf) { fscanf(sf, "%d %d %d %d", &cur_ssi, &cur_encr, &cur_callid, &cur_idx); fclose(sf); }
			}
			/* Log is_traffic for call_recorder to learn */
			if (cur_ssi > 0 && tms->cur_burst.is_traffic > 3) {
				static int last_logged = -1;
				if (tms->cur_burst.is_traffic != last_logged) {
					last_logged = tms->cur_burst.is_traffic;
					FILE *tf = fopen("/tmp/cur_traffic_idx.txt", "w");
					if (tf) { fprintf(tf, "%d\n"
, tms->cur_burst.is_traffic); fclose(tf); }
				}
			}
			/* Write only if SSI matches AND physical TN matches assigned TN */
			if (cur_ssi > 0 && (cur_idx == 0 || t_phy_state.time.tn == cur_idx))
				snprintf(fname, sizeof(fname), "%s/call_%d_%d_%d.out",
					tms->dumpdir, cur_callid, cur_ssi, tms->tsn);
			else
				snprintf(fname, sizeof(fname), "%s/traffic_%d_%d.out",
					tms->dumpdir, tms->cur_burst.is_traffic, tms->tsn);
		}
		f = fopen(fname, "ab");
		if (!f) {
			fprintf(stderr, "Could not open dump file %s for writing: %s\n", fname, strerror(errno));
			exit(1);
		}

		/* Write it */
		fwrite(block, sizeof(int16_t), 690, f);
		fclose(f);

		/* Write used ssi */
		snprintf(fname, sizeof(fname), "%s/traffic_%d_%d.txt", tms->dumpdir,
			tms->cur_burst.is_traffic, tms->tsn);
		f = fopen(fname, "a");
		fprintf(f, "%d\n", tms->ssi);
		fclose(f);
		}

                /* send voice frames - only when encrypted call active */
                /* Send decrypted to port (telive-1: encrypted monitor) */
                if (tetra_hack_live_socket && decrypted) {
                        sprintf(tmpstr,"TRA:%2.2x RX:%2.2x DECR:%i\0",tms->cur_burst.is_traffic,tetra_hack_rxid,decrypted);
                        memcpy(tmpstr+20,block,sizeof(block));

                        sendto(tetra_hack_live_socket, (char *)&tmpstr, sizeof(block)+20, 0, (struct sockaddr *)&tetra_hack_live_sockaddr, tetra_hack_socklen);

                }
                /* Send ALL frames to port+1 (telive-2: unencrypted monitor) */
                { int _idx=tms->cur_burst.is_traffic;
                  int _idx_encr=_burst_encr?((_idx>0&&_idx<64)?tms->voice_encr_idx[_idx]:tms->voice_encr):0;
                if (tetra_hack_live_socket2 && _idx_encr==0 && tms->ssi > 0) {
                        sprintf(tmpstr,"TRA:%2.2x RX:%2.2x DECR:0\0",tms->cur_burst.is_traffic,tetra_hack_rxid); /* B7fix: clear frames are not decrypted */
                        memcpy(tmpstr+20,block,sizeof(block));
                        sendto(tetra_hack_live_socket2, (char *)&tmpstr, sizeof(block)+20, 0, (struct sockaddr *)&tetra_hack_live_sockaddr2, tetra_hack_socklen);

                } }

		goto out;
	}

	int pdu_bits = 0;
	uint32_t offset = 0;
	uint8_t *orig_head = msg->head; /* The true start of the timeslot */
	uint8_t *orig_tail = msg->tail; /* The true end of the timeslot */
	while (offset < tbp->type1_bits - 16) {
		/* send Rx time along with the TMV-UNITDATA.ind primitive */
		memcpy(&tup->tdma_time, &tcd->time, sizeof(tup->tdma_time));

		/* Parse MAC element in timeslot (just one, possibly more later in the loop) */
		pdu_bits = upper_mac_prim_recv(&ttp->oph, tms);

		/* Check if we are done (-1 returned) */
		if (pdu_bits < 0)
			break;

		/* Not done */
		/* Increment head and l1h ptrs */
		/* Reset tail to end of msg (may be altered by removing FCS) */
		offset += pdu_bits;
		msg->head = orig_head + offset;		/* New head is old head plus parsed len from prev msg */
		msg->tail = orig_tail;			/* Restore original tail */
		msg->len = msg->tail - msg->head;	/* Fixup len */
		msg->l1h = msg->head;
		msg->l2h = 0;
		msg->l3h = 0;
		msg->l4h = 0;
	}

out:
	talloc_free(msg);
	talloc_free(ttp);
}
