/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * sdprecord.h - the Audio Source record in sdpd. SPEC.md D3.
 */

#ifndef BTMGRD_SDPRECORD_H_
#define	BTMGRD_SDPRECORD_H_

/* The sdpd session that holds the record, or NULL when it failed (D3.2). */
void	*source_record_register(void);

/* Accepts NULL. */
void	 source_record_remove(void *session);

#endif /* !BTMGRD_SDPRECORD_H_ */
