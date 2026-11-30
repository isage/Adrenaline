/*
	Adrenaline
	Copyright (C) 2026, Adrenaline contributors

	This program is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	This program is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
 * Entry of the crash handler (debug builds only), see crash_report.c.
 *
 * sceExceptionManager jumps here, still in exception state, for every
 * exception no module handles.  It has put away what it used on the way:
 *
 *   cop0 control 0  EPC       control 2  Status    control 3  Cause
 *   cop0 control 4  v0        control 5  v1
 */

#ifdef DEBUG

	.set noreorder
	.set noat

	.global CrashHandlerStub

	.extern g_crash
	.extern CrashPark

/* Offsets into CrashContext */
#define CTX_BUSY        0
#define CTX_EPC         4
#define CTX_CAUSE       8
#define CTX_BAD_ADDRESS 12
#define CTX_STATUS      16
#define CTX_GPR(n)      (20 + 4*(n))

#define STATUS_IE       0x01
#define STATUS_USER     0x18

	.text
	.align 2

	.ent CrashHandlerStub
CrashHandlerStub:
	.word      0                                /* the next handler, set by sceExceptionManager */
	.word      0

	lui        $v1, %hi(g_crash)
	addiu      $v1, $v1, %lo(g_crash)

	/* Only the first crash is kept: a second one means the report itself failed */
	lw         $v0, CTX_BUSY($v1)
	bnez       $v0, halt
	li         $v0, 1
	sw         $v0, CTX_BUSY($v1)

	cfc0       $v0, $0
	sw         $v0, CTX_EPC($v1)
	cfc0       $v0, $3
	sw         $v0, CTX_CAUSE($v1)
	mfc0       $v0, $8
	sw         $v0, CTX_BAD_ADDRESS($v1)
	cfc0       $v0, $2
	sw         $v0, CTX_STATUS($v1)

	sw         $zero, CTX_GPR(0)($v1)
	sw         $1,  CTX_GPR(1)($v1)
	cfc0       $v0, $4
	sw         $v0, CTX_GPR(2)($v1)
	cfc0       $v0, $5
	sw         $v0, CTX_GPR(3)($v1)
	sw         $4,  CTX_GPR(4)($v1)
	sw         $5,  CTX_GPR(5)($v1)
	sw         $6,  CTX_GPR(6)($v1)
	sw         $7,  CTX_GPR(7)($v1)
	sw         $8,  CTX_GPR(8)($v1)
	sw         $9,  CTX_GPR(9)($v1)
	sw         $10, CTX_GPR(10)($v1)
	sw         $11, CTX_GPR(11)($v1)
	sw         $12, CTX_GPR(12)($v1)
	sw         $13, CTX_GPR(13)($v1)
	sw         $14, CTX_GPR(14)($v1)
	sw         $15, CTX_GPR(15)($v1)
	sw         $16, CTX_GPR(16)($v1)
	sw         $17, CTX_GPR(17)($v1)
	sw         $18, CTX_GPR(18)($v1)
	sw         $19, CTX_GPR(19)($v1)
	sw         $20, CTX_GPR(20)($v1)
	sw         $21, CTX_GPR(21)($v1)
	sw         $22, CTX_GPR(22)($v1)
	sw         $23, CTX_GPR(23)($v1)
	sw         $24, CTX_GPR(24)($v1)
	sw         $25, CTX_GPR(25)($v1)
	sw         $26, CTX_GPR(26)($v1)
	sw         $27, CTX_GPR(27)($v1)
	sw         $28, CTX_GPR(28)($v1)
	sw         $29, CTX_GPR(29)($v1)
	sw         $30, CTX_GPR(30)($v1)
	sw         $31, CTX_GPR(31)($v1)

	/* With interrupts off no other thread would ever run to write the report */
	cfc0       $v0, $2
	andi       $v0, $v0, STATUS_IE
	beqz       $v0, halt
	nop

	/* Leave the exception into CrashPark: the thread that crashed, now in kernel mode */
	lui        $v0, %hi(CrashPark)
	addiu      $v0, $v0, %lo(CrashPark)
	mtc0       $v0, $14

	mfc0       $v0, $12
	li         $v1, ~STATUS_USER
	and        $v0, $v0, $v1
	mtc0       $v0, $12

	move       $k1, $zero
	eret

halt:
	b          halt
	nop
	.end CrashHandlerStub

#endif