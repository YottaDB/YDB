/****************************************************************
 *                                                              *
 * Copyright (c) 2011-2026 Fidelity National Information	*
 * Services, Inc. and/or its subsidiaries. All rights reserved.	*
 *                                                              *
 *      This source code contains the intellectual property     *
 *      of its copyright holder(s), and is made available       *
 *      under a license.  If you do not know the terms of       *
 *      the license, please stop and do not read further.       *
 *                                                              *
 ****************************************************************/

#ifndef SECSHR_CLIENT_HANDLER_INCLUDED
#define SECSHR_CLIENT_HANDLER_INCLUDED

void client_timer_handler(TID tid, int4 len, void *data);
int send_mesg2gtmsecshr(unsigned int, unsigned int, char *, int);
int create_server(void);

#endif /* SECSHR_HANDLER_INCLUDED */
