/****************************************************************
 *								*
 * Copyright (c) 2025-2026 YottaDB LLC and/or its subsidiaries.	*
 * All rights reserved.						*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#ifndef ZYENCODE_ZYDECODE_DEF_DEFINED

#include "cdb_sc.h"
#include "t_retry.h"
#include "tp_restart.h"
#include "libyottadb.h"
#include "util.h"		/* for OUT_BUFF_SIZE */

#define ARG1_LCL 1
#define ARG1_GBL 2
#define ARG2_LCL 4
#define ARG2_GBL 8
#define IND1 0
#define IND2 1
#define ARG1_IS_LCL(arg) (arg & ARG1_LCL)
#define ARG1_IS_GBL(arg) (arg & ARG1_GBL)
#define ARG2_IS_LCL(arg) (arg & ARG2_LCL)
#define ARG2_IS_GBL(arg) (arg & ARG2_GBL)

/* Reset the state of a running ZYDECODE or ZYENCODE: the argument types that op_zydecode_arg() and op_zyencode_arg() saved, the
 * JSON buffers, and zgoto_abandoned_zydecode. op_zydecode() and op_zyencode() reset them as the command finishes, and
 * mdb_condition_handler(), goframes(), and op_zydecode() after a ZGOTO use this macro when the command does not finish. A buffer
 * pointer is set to NULL after the buffer is freed, as there is no other way to ensure no double free() can happen. system_free()
 * defers interrupts even for NULL, so skip it then.
 */
#define RESET_ZYENCODE_ZYDECODE_STATE												\
MBSTART {															\
	GBLREF	int		zydecode_args, zyencode_args;									\
	GBLREF	ydb_string_t	zydecode_json, zyencode_json;									\
	GBLREF	boolean_t	zgoto_abandoned_zydecode;									\
																\
	zydecode_args = zyencode_args = 0;											\
	zgoto_abandoned_zydecode = FALSE;											\
	if (NULL != zydecode_json.address)											\
	{															\
		system_free(zydecode_json.address);	/* Created by op_zydecode() */						\
		zydecode_json.address = NULL;											\
	}															\
	zydecode_json.length = 0;												\
	if (NULL != zyencode_json.address)											\
	{															\
		system_free(zyencode_json.address);	/* Created by yed_encode_json() */					\
		zyencode_json.address = NULL;											\
	}															\
	zyencode_json.length = 0;												\
} MBEND

/* A ZGOTO out of a trigger that a ZYDECODE or ZYENCODE fired, from the trigger code or from a $ZINTERRUPT that runs there, abandons
 * the command if the ZGOTO goes on in the frame of the command or an older one (frames have lower addresses the newer they are). No
 * error reaches mdb_condition_handler() to reset the state of the command then, so goframes() invokes this macro with CONT_FP the
 * frame that execution goes on in. When ydb_simpleapi_ch() is the current condition handler, as it is when ZYDECODE's ydb_set_s()
 * fired the trigger, except for a spanning node (below), MUM_TSTART returns control to that call, and ZYDECODE stops (see
 * END_ZYDECODE_IF_ABANDONED). Otherwise MUM_TSTART goes straight to the M code, so reset the state here. For ZYDECODE, that is so
 * when the ZGOTO goes below a trigger in which ZYDECODE runs, from one that ZYDECODE fired, and when ZYDECODE's ydb_set_s() sets a
 * spanning node outside a transaction, as gvcst_put() then establishes gvcst_put_ch() ahead of ydb_simpleapi_ch() before it fires
 * the trigger. goframes() also unwinds the frames of a trigger for an error that the trigger does not handle. For a spanning node,
 * this macro then resets the state early, but the error still goes back to ZYDECODE, through gvcst_put_ch() and ydb_simpleapi_ch(),
 * and ZYDECODE then reports it.
 */
#define ABANDON_ZYENCODE_ZYDECODE_UNLESS_RESUMED(CONT_FP)									\
MBSTART {															\
	GBLREF	int		zydecode_args, zyencode_args;									\
	GBLREF	stack_frame	*zyencode_zydecode_fp;										\
																\
	if ((zydecode_args || zyencode_args) && ((CONT_FP) >= zyencode_zydecode_fp) && (&ydb_simpleapi_ch != ctxt->ch))		\
		RESET_ZYENCODE_ZYDECODE_STATE;											\
} MBEND

/* op_zg1() and op_zgoto() invoke this macro before their MUM_TSTART, after a ZGOTO that unwound a trigger or went to a call-in base
 * frame. The ZGOTO abandons ZYDECODE if yed_decode_json() is running for it and the ZGOTO goes on in the frame of ZYDECODE or an
 * older one. Only ZYDECODE fires triggers while yed_m_command is TRUE, as ZYENCODE sets its target after yed_encode_json() returns.
 *
 * If ydb_simpleapi_ch() is the current condition handler, MUM_TSTART returns control to ZYDECODE's ydb_set_s(), with
 * ERR_REPEATERROR. Set zgoto_abandoned_zydecode then: for ydb_simpleapi_ch() to have ydb_set_s() return ERR_REPEATERROR, which ends
 * the decode, but to leave $ZSTATUS and $ECODE alone, as the ZGOTO is no error, and for GO_ON_IF_ZGOTO_ABANDONED_ZYDECODE to go on
 * where the ZGOTO says, as MUM_TSTART does after a ZGOTO out of a trigger that SET or MERGE fired. An error that the trigger does
 * not handle also unwinds its frames with goframes(), but ydb_set_s() returns that error to ZYDECODE, so only a ZGOTO sets
 * zgoto_abandoned_zydecode.
 *
 * Otherwise MUM_TSTART goes straight to the M code (see ABANDON_ZYENCODE_ZYDECODE_UNLESS_RESUMED), past the rest of
 * yed_decode_json() and op_zydecode(), whose frames are on the C stack until then. So yed_done_after_zgoto() frees what they
 * allocated, and makes the routine that YED_INIT found active again, as they would have. goframes() cannot do this, as it also
 * unwinds a trigger for an error, after which they go on and free it all themselves.
 */
void	yed_done_after_zgoto(void);	/* in ydb_decode_s.c */

#define END_ZYDECODE_IF_ABANDONED												\
MBSTART {															\
	GBLREF	boolean_t	yed_m_command, zgoto_abandoned_zydecode;							\
	GBLREF	stack_frame	*zyencode_zydecode_fp;										\
	GBLREF	uint4		dollar_tlevel;											\
																\
	if (yed_m_command && (frame_pointer >= zyencode_zydecode_fp))								\
	{															\
		if (&ydb_simpleapi_ch == ctxt->ch)										\
		{														\
			zgoto_abandoned_zydecode = TRUE;									\
			/* A TROLLBACK or TCOMMIT in the trigger, or the ZGOTO, can lower $TLEVEL but not raise it, so give	\
			 * the UNWIND in ydb_simpleapi_ch() the new $TLEVEL							\
			 */													\
			assert(ctxt->dollar_tlevel >= dollar_tlevel);								\
			DEBUG_ONLY(ctxt->dollar_tlevel = dollar_tlevel;)							\
		} else														\
			yed_done_after_zgoto();											\
	}															\
} MBEND

/* After END_ZYDECODE_IF_ABANDONED sets zgoto_abandoned_zydecode, ydb_set_s() returns ERR_REPEATERROR, which ends the decode, and
 * op_zydecode() invokes this macro once it has freed the JSON and the subscripts, to reset the state and go on where the ZGOTO
 * says: MUM_TSTART resumes frame_pointer, the frame that the ZGOTO went on in. It does so before it restores its target as the
 * naked reference, which a ZGOTO out of a trigger that SET fired leaves as the node that the SET updated. As after a ZGOTO out of a
 * trigger that MERGE fired, the command leaves the mv_stents that it pushed, which the ZGOTO unwound, or which the frame that it
 * went on in unwinds when it ends.
 */
#define GO_ON_IF_ZGOTO_ABANDONED_ZYDECODE											\
MBSTART {															\
	GBLREF	boolean_t	zgoto_abandoned_zydecode;									\
	GBLREF	stack_frame	*frame_pointer;	/* for MUM_TSTART */								\
																\
	if (zgoto_abandoned_zydecode)												\
	{															\
		RESET_ZYENCODE_ZYDECODE_STATE;											\
		MUM_TSTART;													\
	}															\
} MBEND

/* Construct stacked error objects out of nested errors returned from yed_decode_json() and yed_encode_json(), called by
 * the runtime commands, ZYENCODE or ZYDECODE. An error with arguments that they can return needs a case below that gets
 * the arguments from $ZSTATUS, as the default case issues the error without them.
 *	STATUS is the status error code for the error being parsed and re-thrown
 *	ERRCODE is which *INCOMPL error begins the stacked error object
 */
#define ENCODE_DECODE_NESTED_RTS_ERROR(STATUS, ERRCODE)										\
{																\
	unsigned long long	len1, len2;											\
	char			*zs1, *zs2, *zs3, *zs4, zstatus[2 * OUT_BUFF_SIZE], error_str[YDB_MAX_ERRORMSG];		\
																\
	GBLREF	unsigned char	t_fail_hist[CDB_MAX_TRIES];									\
	GBLREF	size_t		gtmMallocErrorSize;										\
	GBLREF	unsigned char	*gtmMallocErrorCallerid;									\
	GBLREF	int		tprestart_state;										\
																\
	/* $ZSTATUS can be up to 2 * OUT_BUFF_SIZE bytes (set_zstatus()), as with a GVSUBOFLOW of a long key */			\
	ydb_zstatus(zstatus, SIZEOF(zstatus));											\
																\
	/* STATUS codes other than YDB_TP_RESTART are negative, we need positive for rts_error_csa(), hence -STATUS below */	\
	switch(STATUS)														\
		{														\
		case YDB_TP_RESTART:												\
			/* Begin the restart, unless it began in a trigger that the command fired. Then t_retry() is done and	\
			 * tp_restart() is under way: it stopped at the trigger's base frame and rethrew TPRETRY, and		\
			 * gtm_trigger() unwound that frame and rethrew TPRETRY again, which the SimpleAPI call that fired the	\
			 * trigger returned as YDB_TP_RESTART. That leaves tprestart_state not TPRESTART_STATE_NORMAL, so	\
			 * signal TPRETRY again with INVOKE_RESTART, for mdb_condition_handler() to continue the restart.	\
			 */													\
			if (TPRESTART_STATE_NORMAL == tprestart_state)								\
				t_retry(t_fail_hist[t_tries]);									\
			else													\
				INVOKE_RESTART;											\
			break;													\
		case YDB_ERR_GVSUBOFLOW:											\
		case YDB_ERR_REC2BIG:												\
			/* NOTE: This might need to change if the ERR_GVSUBOFLOW, ERR_REC2BIG or ERR_GVIS format changes */	\
			/* we need to get at the dynamic data represented by !UL, !UL, and !AD, and at the global variable	\
			 * of the GVIS after the error, to stack the errors correctly						\
			 */													\
			zs1 = (YDB_ERR_REC2BIG == STATUS) ? "-E-REC2BIG, " : "-E-GVSUBOFLOW, ";	/* the message */		\
			zs1 = strstr(zstatus, zs1);										\
			if (NULL == zs1)											\
				break;												\
			zs1 = strstr(zs1, " (");										\
			if (NULL == zs1)											\
				break;												\
			len1 = STRTOU64L(zs1 + 2, NULL, 10);	/* the length */						\
			zs1 = strstr(zs1 + 2, "maximum (");									\
			if (NULL == zs1)											\
				break;												\
			len2 = STRTOU64L(zs1 + 9, NULL, 10);	/* the maximum */						\
			zs1 = strstr(zs1 + 9, "for region: ");									\
			if (NULL == zs1)											\
				break;												\
			zs1 += 12;	/* move to the region */								\
			zs2 = strstr(zs1, ",%YDB-I-GVIS, ");									\
			if (NULL == zs2)											\
				break;												\
			zs3 = strstr(zs2, "Global variable: ");									\
			if (NULL == zs3)											\
				break;												\
			zs3 += 17;	/* move to the global variable, which is the rest of $ZSTATUS */			\
			*zs2 = '\0';	/* turn substring pointers in to C strings */						\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(12) ERRCODE, 0, -STATUS, 4, (int)len1, (int)len2,			\
				LEN_AND_STR(zs1), ERR_GVIS, 2, LEN_AND_STR(zs3));						\
			break;													\
		case YDB_ERR_DBFILERR:												\
			/* NOTE: This might need to change if the ERR_DBFILERR format changes */				\
			/* we need to get at the dynamic data represented by !AD, and at the TEXT and the errno after the file	\
			 * name, if any, to stack the errors correctly. The file name and the text end where the next message	\
			 * starts.												\
			 */													\
			zs1 = strstr(zstatus, "Error with database file ");							\
			if (NULL == zs1)											\
				break;												\
			zs1 += 25;	/* move to the file name */								\
			zs3 = NULL;	/* the text of the TEXT after the file name, if any */					\
			len2 = 0;	/* the errno after the file name or the TEXT, if any */					\
			zs2 = strstr(zs1, ",%");										\
			if (NULL != zs2)											\
			{													\
				*zs2++ = '\0';	/* turn substring pointers in to C strings */					\
				if (0 == strncmp(zs2, "%YDB-I-TEXT, ", 13))							\
				{												\
					zs3 = zs2 + 13;										\
					zs2 = strstr(zs3, ",%");								\
					if (NULL != zs2)									\
						*zs2++ = '\0';									\
				}												\
				if ((NULL != zs2) && (0 == strncmp(zs2, "%SYSTEM-E-ENO", 13)))					\
					len2 = STRTOU64L(zs2 + 13, NULL, 10);							\
			}													\
			if ((NULL != zs3) && (0 != len2))									\
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(11) ERRCODE, 0, -STATUS, 2, LEN_AND_STR(zs1),		\
					ERR_TEXT, 2, LEN_AND_STR(zs3), (int)len2);						\
			if (NULL != zs3)											\
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(10) ERRCODE, 0, -STATUS, 2, LEN_AND_STR(zs1),		\
					ERR_TEXT, 2, LEN_AND_STR(zs3));								\
			if (0 != len2)												\
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(7) ERRCODE, 0, -STATUS, 2, LEN_AND_STR(zs1), (int)len2);	\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, -STATUS, 2, LEN_AND_STR(zs1));			\
			break;													\
		case YDB_ERR_DBPRIVERR:												\
			/* NOTE: This might need to change if the ERR_DBPRIVERR format changes */				\
			/* we need to get at the dynamic data represented by !AD, which ends where the next message starts,	\
			 * if any												\
			 */													\
			zs1 = strstr(zstatus, "operation for file: ");								\
			if (NULL == zs1)											\
				break;												\
			zs1 += 20;	/* move to the file name */								\
			zs2 = strstr(zs1, ",%");										\
			if (NULL != zs2)											\
				*zs2 = '\0';	/* turn substring pointers in to C strings */					\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, -STATUS, 2, LEN_AND_STR(zs1));			\
			break;													\
		case YDB_ERR_NULSUBSC:												\
			/* NOTE: This might need to change if the ERR_NULSUBSC format changes */				\
			/* we need to get at the dynamic data represented by !AD and !AD, and at the global variable of the	\
			 * GVIS after the error, to stack the errors correctly							\
			 */													\
			zs1 = strstr(zstatus, "-E-NULSUBSC, ");									\
			if (NULL == zs1)											\
				break;												\
			zs1 += 13;	/* move to the operation */								\
			zs2 = strstr(zs1, " Null subscripts are not allowed for database file: ");				\
			if (NULL == zs2)											\
				break;												\
			zs3 = zs2 + 52;	/* move to the file name */								\
			zs4 = strstr(zs3, ",%YDB-I-GVIS, ");									\
			if (NULL == zs4)											\
				break;												\
			*zs2 = '\0';	/* turn substring pointers in to C strings */						\
			*zs4 = '\0';												\
			zs4 = strstr(zs4 + 1, "Global variable: ");								\
			if (NULL == zs4)											\
				break;												\
			zs4 += 17;	/* move to the global variable, which is the rest of $ZSTATUS */			\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(12) ERRCODE, 0, -STATUS, 4, LEN_AND_STR(zs1), LEN_AND_STR(zs3),	\
				ERR_GVIS, 2, LEN_AND_STR(zs4));									\
			break;													\
		case YDB_ERR_LVUNDEF:												\
			/* NOTE: This might need to change if the ERR_LVUNDEF format changes */					\
			zs1 = strstr(zstatus, "variable: ");									\
			if (NULL == zs1)											\
				break;												\
			zs1 += 10;												\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, -STATUS, 2, LEN_AND_STR(zs1));			\
			break;													\
		case YDB_ERR_GVUNDEF:												\
			/* NOTE: This might need to change if the ERR_GVUNDEF format changes */					\
			zs1 = strstr(zstatus, "undefined: ");									\
			if (NULL == zs1)											\
				break;												\
			zs1 += 11;												\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, -STATUS, 2, LEN_AND_STR(zs1));			\
			break;													\
		case YDB_ERR_INVSTRLEN:												\
			/* NOTE: This might need to change if the ERR_INVSTRLEN format changes */				\
			/* we need to get at the dynamic data represented by !UL to stack the errors correctly */		\
			zs1 = strstr(zstatus, "length ");									\
			if (NULL == zs1)											\
				break;												\
			zs1 += 7;												\
			errno = 0;												\
			len1 = STRTOU64L(zs1, NULL, MAX_DIGITS_IN_INT);								\
			if (errno)												\
			{													\
				SNPRINTF(error_str, YDB_MAX_ERRORMSG, "STRTOU64L(): %s", STRERROR(errno));			\
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, ERR_TEXT, 2, LEN_AND_STR(error_str));	\
			}													\
			zs2 = strstr(zstatus, "max ");										\
			if (NULL == zs2)											\
				break;												\
			zs2 += 4;												\
			errno = 0;												\
			len2 = STRTOU64L(zs2, NULL, MAX_DIGITS_IN_INT);								\
			if (errno)												\
			{													\
				SNPRINTF(error_str, YDB_MAX_ERRORMSG, "STRTOU64L(): %s", STRERROR(errno));			\
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, ERR_TEXT, 2, LEN_AND_STR(error_str));	\
			}													\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, -STATUS, 2, len1, len2);				\
			break;													\
		case YDB_ERR_INVVARNAME:											\
			/* NOTE: This might need to change if the ERR_INVVARNAME format changes */				\
			/* we need to get at the dynamic data represented by !AD to stack the errors correctly */		\
			zs1 = strstr(zstatus, "name ");										\
			if (NULL == zs1)											\
				break;												\
			zs1 += 5;												\
			zs2 = strstr(zstatus, " supplied");									\
			if (NULL == zs2)											\
				break;												\
			*zs2 = '\0';	/* turn substring pointers in to C strings */						\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, -STATUS, 2, LEN_AND_STR(zs1));			\
			break;													\
		case YDB_ERR_PARAMINVALID:											\
			/* NOTE: This might need to change if the ERR_PARAMINVALID format changes */				\
			/* we need to get at the dynamic data represented by !AD to stack the errors correctly */		\
			zs1 = strstr(zstatus, "PARAMINVALID, ");								\
			if (NULL == zs1)											\
				break;												\
			zs1 += 14;	/* move to end of substring */								\
			zs2 = strstr(zstatus, " parameter specified in ");							\
			if (NULL == zs2)											\
				break;												\
			zs3 = zs2 + 24;	/* move to end of substring */								\
			zs4 = strstr(zstatus, " call");										\
			if (NULL == zs4)											\
				break;												\
			*zs2 = *zs4 = '\0';	/* turn substring pointers in to C strings */					\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(8) ERRCODE, 0, -STATUS, 4, LEN_AND_STR(zs1), LEN_AND_STR(zs3));	\
			break;													\
		case YDB_ERR_SIMPLEAPINEST:											\
			/* NOTE: This might need to change if the ERR_SIMPLEAPINEST format changes */				\
			/* we need to get at the dynamic data represented by !AZ to stack the errors correctly */		\
			zs1 = strstr(zstatus, "nest call of ");									\
			if (NULL == zs1)											\
				break;												\
			zs1 += 13;	/* move to end of substring */								\
			zs2 = strstr(zs1, " with a call to ");									\
			if (NULL == zs2)											\
				break;												\
			zs3 = zs2 + 16;	/* move to end of substring */								\
			zs4 = strstr(zs3, " - nesting");									\
			if (NULL == zs4)											\
				break;												\
			*zs2 = *zs4 = '\0';	/* turn substring pointers in to C strings */					\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, -STATUS, 2, zs1, zs3);				\
			break;													\
		case YDB_ERR_JANSSONINVALIDJSON:										\
		case YDB_ERR_JANSSONDLERROR:											\
		case YDB_ERR_JANSSONENCODEERROR:										\
			/* NOTE: This might need to change if the ERR_JANSSON* format changes */				\
			/* we need to get at the dynamic data represented by !AD to stack the errors correctly */		\
			zs1 = strstr(zstatus, ": ");										\
			if (NULL == zs1)											\
				break;												\
			zs1 += 2;	/* move to end of substring */								\
			zs2 = strstr(zstatus, " - in ");									\
			if (NULL == zs2)											\
				break;												\
			zs3 = zs2 + 6;	/* move to end of substring */								\
			zs4 = strstr(zstatus, " call");										\
			if (NULL == zs4)											\
				break;												\
			*zs2 = *zs4 = '\0';	/* turn substring pointers in to C strings */					\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(8) ERRCODE, 0, -STATUS, 4, LEN_AND_STR(zs1), LEN_AND_STR(zs3));	\
			break;													\
		case YDB_ERR_MALLOCCRIT:											\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, -STATUS, 2,					\
				gtmMallocErrorSize, gtmMallocErrorCallerid);							\
			break;													\
		case YDB_ERR_SYSCALL:												\
			/* NOTE: This might need to change if the ERR_SYSCALL format changes */					\
			/* we need to get at the dynamic data represented by !AD, !AD, and !UL, and at the errno after		\
			 * it, to stack the errors correctly									\
			 */													\
			zs1 = strstr(zstatus, "system call ");									\
			if (NULL == zs1)											\
				break;												\
			zs1 += 12;	/* move to end of substring */								\
			zs2 = strstr(zs1, " -- called from module ");								\
			if (NULL == zs2)											\
				break;												\
			zs3 = zs2 + 23;	/* move to end of substring */								\
			zs4 = strstr(zs3, " at line ");										\
			if (NULL == zs4)											\
				break;												\
			*zs2 = *zs4 = '\0';	/* turn substring pointers in to C strings */					\
			len1 = STRTOU64L(zs4 + 9, NULL, 10);	/* the line number */						\
			zs4 = strstr(zs4 + 9, "%SYSTEM-E-ENO");									\
			if (NULL == zs4)											\
				rts_error_csa(CSA_ARG(NULL) VARLSTCNT(9) ERRCODE, 0, -STATUS, 5, LEN_AND_STR(zs1),		\
					LEN_AND_STR(zs3), (int)len1);								\
			len2 = STRTOU64L(zs4 + 13, NULL, 10);	/* the errno */							\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(10) ERRCODE, 0, -STATUS, 5, LEN_AND_STR(zs1),			\
				LEN_AND_STR(zs3), (int)len1, (int)len2);							\
			break;													\
		default:													\
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(3) ERRCODE, 0, -STATUS);						\
			break;													\
	}															\
	/* Catch strstr library call errors from above - no errno */								\
	rts_error_csa(CSA_ARG(NULL) VARLSTCNT(6) ERRCODE, 0, ERR_TEXT, 2, LEN_AND_LIT("See $ZSTATUS for details"));		\
}

#define ZYENCODE_ZYDECODE_DEF_DEFINED
#endif
