/****************************************************************
 *								*
 * Copyright (c) 2022-2026 Fidelity National Information	*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *								*
 *	This source code contains the intellectual property	*
 *	of its copyright holder(s), and is made available	*
 *	under a license.  If you do not know the terms of	*
 *	the license, please stop and do not read further.	*
 *								*
 ****************************************************************/

#include "mdef.h"
#include <errno.h>
#include "gtm_socket.h"
#include "gtm_inet.h"
#include "gtm_netdb.h"
#include "gtm_ipv6.h"
#include "gtm_stdio.h"
#include "gtm_string.h"
#include "io.h"
#include "iosocketdef.h"
#include "gtmio.h"

error_def(ERR_GETSOCKOPTERR);
error_def(ERR_SETSOCKOPTERR);

int iosocket_getsockopt(socket_struct *socketptr, char *optname, int option, int level, void *optvalue,
	GTM_SOCKLEN_TYPE *optvaluelen, boolean_t freesocket)
{
	boolean_t		trap;
	char			*errptr, *sockopt_errptr;
	d_socket_struct		*dsocketptr;
	int4			errlen, real_errno;
	ssize_t			status;

	real_errno = 0;
	if (-1 == (status = getsockopt(socketptr->sd, level, option, optvalue,
					optvaluelen)))
	{
		real_errno = errno;
		dsocketptr = socketptr->dev;
		errptr = (char *)STRERROR(real_errno);
		errlen = STRLEN(errptr);
		trap = socketptr->ioerror;
		SET_DOLLARDEVICE_ONECOMMA_ERRSTR(dsocketptr->iod, errptr, errlen);
		/* 
		 * Free/close only when the caller owns the socket (freesocket): iosocket_use passes FALSE for a
		 * shallow copy that shares the live socket's sd/buffer/sa storage. Report only under IOERROR=TRAP,
		 * independent of freesocket, so a NOTRAP caller returns FALSE (and sets $device) without an error.
		 */
		if (freesocket)
		{
			if (FD_INVALID != socketptr->sd)
			{
				close(socketptr->sd);	/* Don't leave a dangling socket around */
				socketptr->sd = FD_INVALID;
			}
			SOCKET_FREE(socketptr);
		}
		if (trap)
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(7) ERR_GETSOCKOPTERR, 5,
			      LEN_AND_STR(optname), real_errno, errlen, errptr);
		return FALSE;
	}
	return TRUE;
}

int iosocket_setsockopt(socket_struct *socketptr, char *optname, int option, int level, void *optvalue,
	GTM_SOCKLEN_TYPE optvaluelen, boolean_t freesocket)
{
	boolean_t		trap;
	char			*errptr, *sockopt_errptr;
	d_socket_struct		*dsocketptr;
	int4			errlen, real_errno;
	ssize_t			status;

	real_errno = 0;
	if (-1 == (status = setsockopt(socketptr->sd, level, option, optvalue,
					optvaluelen)))
	{
		real_errno = errno;
		dsocketptr = socketptr->dev;
		errptr = (char *)STRERROR(real_errno);
		errlen = STRLEN(errptr);
		trap = socketptr->ioerror;
		SET_DOLLARDEVICE_ONECOMMA_ERRSTR(dsocketptr->iod, errptr, errlen);
		/* 
		 * Free/close only when the caller owns the socket (freesocket): iosocket_use passes FALSE for a
		 * shallow copy that shares the live socket's sd/buffer/sa storage. Report only under IOERROR=TRAP,
		 * independent of freesocket, so a NOTRAP caller returns FALSE (and sets $device) without an error.
		 */
		if (freesocket)
		{
			if (FD_INVALID != socketptr->sd)
			{
				close(socketptr->sd);	/* Don't leave a dangling socket around */
				socketptr->sd = FD_INVALID;
			}
			SOCKET_FREE(socketptr);
		}
		if (trap)
			rts_error_csa(CSA_ARG(NULL) VARLSTCNT(7) ERR_SETSOCKOPTERR, 5,
			      LEN_AND_STR(optname), real_errno, errlen, errptr);
		return FALSE;
	}
	return TRUE;
}
