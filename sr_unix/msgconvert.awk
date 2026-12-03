#################################################################
#								#
# Copyright (c) 2026 Fidelity National Information		#
# Services, Inc. and/or its subsidiaries. All rights reserved.	#
#								#
#	This source code contains the intellectual property	#
#	of its copyright holder(s), and is made available	#
#	under a license.  If you do not know the terms of	#
#	the license, please stop and do not read further.	#
#								#
#################################################################
#
# Converts <facility>.msg into <facility>_ctl.c and (when any message has an /ansi= spec) <facility>_ansi.h
#
# Usage: awk -v copyrightfile=$gtm_tools/copyright.txt -f msgconvert.awk <facility>.msg
#

BEGIN {
	severe["warning"] = 0; severe["success"] = 1; severe["error"] = 2
	severe["info"] = 3; severe["fatal"] = 4; severe["severe"] = 4
	ival["0"] = 0; ival["A"] = 1; ival["B"] = 2; ival["D"] = 3
	ival["I"] = 4; ival["S"] = 4; ival["T"] = 5
	if ("" == copyrightfile) {
		print "msgconvert.awk: need -v copyrightfile=<file>"
		exit 1
	}
	year = strftime("%Y", systime())
	while ((getline ln < copyrightfile) > 0) {
		if (index(ln, "XXXX")) { gsub(/XXXX/, "2001", ln); gsub(/YYYY/, year, ln) }
		hdr[++nhdr] = ln
	}
	close(copyrightfile)
	stars = "****************************************************************"	# 64
}

FNR == 1 {
	base = FILENAME; sub(/.*\//, "", base); sub(/\.msg$/, "", base)
	fn = tolower(base); outc = fn "_ctl.c"; outh = fn "_ansi.h"
}

# .FACILITY	GTM,246/PREFIX=ERR_
/\.FACILITY/ && "" == facnum {
	facspec = $0; gsub(/[ \t]/, "", facspec); sub(/^\.FACILITY/, "", facspec)	# GTM,246/PREFIX=ERR_
	facname = facspec; sub(/,.*/, "", facname)
	facnum = facspec; sub(/^[^,]*,/, "", facnum); sub(/\/.*/, "", facnum)
	prefix = facspec; sub(/.*PREFIX=/, "", prefix)
	next
}

/known undocumented messages/	{ inundoc = 1; next }
/new undocumented error messages/ { inundoc = 0; next }

inundoc && /^!/ {
	if (match($0, /ERR_[A-Z0-9]+/)) undoc[++nu] = substr($0, RSTART + 4, RLENGTH - 4)
	next
}

# Documented messages: MNEMONIC <text>/severity/fao=###[!/ansi=###[/integ][/flag]]
/^[A-Z]/ && "" != facnum {
	cnt++
	mnem = $1
	openpos = index($0, "<"); closepos = index($0, ">")
	text = substr($0, openpos + 1, closepos - openpos - 1); gsub(/"/, "\\\"", text)
	opt = tolower(substr($0, closepos + 1)); gsub(/[ \t]/, "", opt)

	flag = 0; integ = 0; ansi = 0; hasansi = 0
	if (match(opt, /ansi=[0-9]+/)) {
		ansi = substr(opt, RSTART + 5, RLENGTH - 5) + 0; hasansi = 1
		# Pieces after "ansi=###" are the optional integ-id and flag:
		# ""  |  "/integ"  |  "//flag"  |  "/integ/flag"
		nafteransi = split(substr(opt, RSTART + RLENGTH), afteransi, "/")
		if (nafteransi >= 2 && afteransi[2] ~ /^[a-z]$/) integ = ival[toupper(afteransi[2])]
		if (nafteransi >= 3 && afteransi[3] ~ /^[0-9]+$/) flag = afteransi[3] + 0
	} else if (match(opt, /\/\/[0-9]+/)) {
		flag = substr(opt, RSTART + 2, RLENGTH - 2) + 0
	}
	sev = ""; fao = ""
	nopts = split(opt, opts, "/")
	for (i = 1; i <= nopts; i++) {
		field = opts[i]; sub(/!+$/, "", field)
		if (field in severe) sev = severe[field]
		else if (match(field, /^fao=[0-9]+/)) fao = substr(field, 5, RLENGTH - 4)
	}
	msgmnem[cnt] = mnem; msgtext[cnt] = text; msgfao[cnt] = fao
	msgival[cnt] = integ; docidx[mnem] = cnt
	msgcode[cnt] = flag * 268435456 + (facnum + 2048) * 65536 + (cnt + 4096) * 8 + sev
	if (hasansi) ansiopen = 1
	if (ansiopen) { ansiset[cnt] = 1; ansival[cnt] = ansi }
	next
}

# Emit the copyright banner to file fh.  The trailing "i" is an awk-local loop counter.
# Extra params are the only way to declare function locals in awk.
function writecopyright(fh,   i) {
	print "/" stars > fh
	for (i = 1; i <= nhdr; i++) print " *" hdr[i] "*" > fh
	print " " stars "/" > fh
}

END {
	writecopyright(outc)
	print "#include \"mdef.h\"" > outc
	print "#include \"error.h\"" > outc
	print "" > outc
	printf("LITDEF\terr_msg %s[] = {\n", fn) > outc
	for (i = 1; i <= cnt; i++)
		printf("\t{ \"%s\", \"%s\", %s, %d },\n", msgmnem[i], msgtext[i], msgfao[i], msgival[i]) > outc
	print "};\n" > outc
	for (i = 1; i <= cnt; i++)
		printf("LITDEF\tint %s%s = %d;\n", prefix, msgmnem[i], msgcode[i]) > outc
	printf("\n\nLITDEF\tint %s_undocarr[] = {\n", fn) > outc
	if (nu)
		for (i = 1; i <= nu; i++)
			printf("\t%d,\t/* %s */\n", docidx[undoc[i]] - 1, undoc[i]) > outc
	else
		print "\t0\t/* Placeholder to prevent empty array */" > outc
	printf("};\n\n\nGBLDEF\terr_ctl %s_ctl = {\n", fn) > outc
	printf("\t%d,\n\t\"%s\",\n\t&%s[0],\n\t%d,\n\t&%s_undocarr[0],\n\t%d\n};\n\n",
		facnum, facname, fn, cnt, fn, nu) > outc
	close(outc)

	if (ansiopen) {
		writecopyright(outh)
		print "\nconst static readonly int error_ansi[] = {" > outh
		for (i = 1; i <= cnt; i++)
			if (ansiset[i]) printf("\t%4d,\t/* %s */\n", ansival[i], msgmnem[i]) > outh
		print "\t};" > outh
		close(outh)
	}
}
