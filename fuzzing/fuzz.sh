#!/usr/bin/env bash

#################################################################
#								#
# Copyright (c) 2021-2026 YottaDB LLC and/or its subsidiaries.	#
# All rights reserved.						#
#								#
# Original code by Zachary Minneker from Security Innovation.	#
#								#
#	This source code contains the intellectual property	#
#	of its copyright holder(s), and is made available	#
#	under a license.  If you do not know the terms of	#
#	the license, please stop and do not read further.	#
#								#
#################################################################

set -e	# exit on error

PROCS=$(nproc)
INST=$((PROCS - 2))

mkdir env
cd env

# By default, afl-fuzz requires "performance" CPU frequency scaling whereas systems are most likely to have
# "on-demand" CPU frequency scaling. To change that, one would need root access. The consequence of not running
# with "performance" mode is some performance loss as mentioned below. So just set that env var before invoking afl-fuzz.
# From https://afl-1.readthedocs.io/en/latest/user_guide.html.
#	Setting AFL_SKIP_CPUFREQ skips the check for CPU scaling policy. This is useful if you can¿t change the
#	defaults (e.g., no root access to the system) and are OK with some performance loss.
export AFL_SKIP_CPUFREQ=1

# See comment in "fuzzing/instrument.sh" for why this is needed.
export AFL_IGNORE_PROBLEMS=1

# By default, afl-fuzz disables core files of the fuzzed processes. Let them create core files (in the current directory
# if /proc/sys/kernel/core_pattern is "core") as they help analyze crashes that do not reproduce outside the fuzzing
# environment. "cleaner.sh" keeps the first few core files of each afl-fuzz instance in the "env/cores" directory.
export AFL_ALLOW_CORES=1

# By default, afl-fuzz kills a fuzzed process that times out with SIGKILL. If that process is updating a database
# (see "enhanced_fuzz.csh" for when a database is used), that can leave the database damaged (DBDANGER and DBCRERR
# messages in the syslog), which then causes errors in every later process. Send SIGTERM instead (YottaDB defers the
# exit until it is safe, see "sig_init.c.patch"). afl-fuzz also sends this signal to the forkserver when it exits.
export AFL_KILL_SIGNAL=15

# If EDITOR environment variable is set to a gui editor (e.g. gvim), ZEDIT commands that get tested by afl-fuzz below
# would invoke lots of gvim windows in the background and clutter the desktop. Prevent that by unsetting the env var
# in case it is set. In this case, a default editor would be chosen (usually vi) which does not open a new window.
unset EDITOR

# Fuzzing YottaDB will cause it to create files for sure (e.g. OPEN command will create a file).
# Since the leader and/or followers are going to each run their own "yottadb -direct" processes, it is
# possible multiple yottadb processes are manipulating the same file unintentionally at the same time.
# For example if one yottadb process is creating a file while another is deleting the same file etc.
# I am not sure exactly how but SUSPECT that this multi-process interference on the same file can explain
# various rare crashes that we saw during fuzz testing which we were not able to later reproduce.
# To avoid these external interferences, start each yottadb process in its own subdirectory.
# Each afl-fuzz instance runs one of the builds that "instrument.sh" created. Since "ydb_dist" has to point to the
# directory of the yottadb executable that is running (or else we get a YDBDISTUNVERIF error), set "ydb_dist" (and
# "ydb_routines" if it is set, as "enhanced_fuzz.csh" points it to build-instrumented) for each instance. These env vars
# are passed through "env" in the tmux command as a tmux session gets its environment from the tmux server, which is
# started by the first "tmux new-session" below.
# $1 : tmux session name (also the afl-fuzz instance name)
# $2 : -M (Leader) or -S (Follower)
# $3 : build directory name
start_fuzzer() {
	name=$1
	role=$2
	build=$3
	dist=$(cd "../../$build" && pwd)
	envvars="ydb_dist=$(printf %q "$dist")"
	# The yottadb executable is a small program that loads libyottadb.so using dlopen(). Almost all of the instrumented
	# code is in libyottadb.so. The coverage of a library that is loaded after the afl forkserver starts is not recorded
	# (AFL_IGNORE_PROBLEMS hides the afl error about it), which would leave afl-fuzz with coverage of just the yottadb
	# executable (a few tens of edges). So preload libyottadb.so. That needs AFL_MAP_SIZE set to the coverage map size
	# that the executable and the preloaded library need, which AFL_DUMP_MAP_SIZE displays. afl exits with a non-zero
	# status after displaying it, hence the "|| true".
	lib=$dist/libyottadb.so
	mapsize=$(AFL_DUMP_MAP_SIZE=1 LD_PRELOAD=$lib "$dist/yottadb" -dir < /dev/null) || true
	envvars="$envvars AFL_PRELOAD=$(printf %q "$lib") AFL_MAP_SIZE=$mapsize"
	if [ -n "${ydb_routines+set}" ]; then
		routines=${ydb_routines//\/build-instrumented\//\/$build\/}
		routines=${routines//\/build-instrumented)/\/$build)}
		envvars="$envvars ydb_routines=$(printf %q "$routines")"
	fi
	asanopts=""
	if [ "build-instrumented-asan" = "$build" ]; then
		# afl-fuzz requires abort_on_error=1 and symbolize=0. The rest are from YDBTest/com/set_asan_options_env_var.csh.
		asanopts="detect_leaks=0:abort_on_error=1:symbolize=0:unmap_shadow_on_exit=1:verify_asan_link_order=0"
		envvars="$envvars ASAN_OPTIONS=$asanopts"
	fi
	# A fuzzed process that is about to dump a core (e.g. an assert failure or a fatal error like GTMASSERT2) is logged in
	# the "deaths" subdirectory (which "cleaner.sh" does not touch), as afl-fuzz discards the stderr of the process, which
	# has the error (see "gtm_dump_core.c.patch").
	mkdir -p deaths
	envvars="$envvars FUZZ_LOGDIR=$(printf %q "$PWD/deaths")"
	# A trigger is compiled from a temporary file "trgtmpXXXXXX" (and its object file) in "ydb_tmp", which defaults to /tmp.
	# The files are deleted after the compile, but a fuzzed process that dies in the compile (e.g. an assert failure or a
	# fatal error, or afl-fuzz killing it) leaves them in /tmp, at a rate that put more than a million of them there in a
	# few hours. Give each afl-fuzz instance its own "ydb_tmp" (the "tmp" subdirectory, where "cleaner.sh" deletes files
	# older than a minute). That also keeps the other files that go in "ydb_tmp" (e.g. relinkctl files) out of /tmp.
	mkdir -p tmp
	envvars="$envvars ydb_tmp=$(printf %q "$PWD/tmp")"
	if [ -n "${ydb_gbldir+set}" ]; then
		# If "enhanced_fuzz.csh" chose to use a database, give each afl-fuzz instance its own database (in the "db"
		# subdirectory, which "cleaner.sh" does not touch) so a process that dies holding crit, or a damaged database,
		# affects only the fuzzed processes of that instance.
		mkdir db
		(
		cd db || exit 1
		echo "change -segment DEFAULT -file=$PWD/yottadb.dat" > gde.com
		# Create the database in M mode with the default routines (like "enhanced_fuzz.csh" does, before the random
		# env vars are set) as GDE does not work with all of them (e.g. ydb_routines pointing only to the utf8
		# directory of the build, which does not have all the routines GDE needs).
		unset ydb_routines gtmroutines ydb_chset gtm_chset
		export LC_ALL=C ydb_dist=$dist ydb_gbldir=$PWD/yottadb.gld ASAN_OPTIONS=$asanopts
		"$dist/yottadb" -run GDE @gde.com > create.log 2>&1 && "$dist/mupip" create >> create.log 2>&1
		) || { echo "Could not create the database of $name. See $PWD/db/create.log. Exiting."; exit 1; }
		envvars="$envvars ydb_gbldir=$(printf %q "$PWD/db/yottadb.gld")"
		# A fuzzed process that dies while updating this database, and messages about a damaged database, are logged
		# in this directory (see "gtm_dump_core.c.patch" and "util_output.c.patch").
		envvars="$envvars FUZZ_DB_LOGDIR=$(printf %q "$PWD/db")"
		# A fuzzed process can create a statistics database of this database (e.g. with VIEW "STATSHARE"). It goes in
		# "ydb_statsdir", which defaults to "ydb_tmp", where "cleaner.sh" would delete it while it is in use. Keep it in
		# this directory too.
		envvars="$envvars ydb_statsdir=$(printf %q "$PWD/db")"
	fi
	tmux new-session -d -s "$name" "env $envvars afl-fuzz -D -t 5000+ -i ../../inputs -o ../../output $role $name -- ../../$build/yottadb -dir"
	tmux new-session -d -s "Cleaner$name" "../../cleaner.sh $name"
}

echo "Creating leader..."
mkdir Leader
# Running in sub-shell below to avoid "cd .." at end (prevents SC2103 warning from shellcheck)
(
cd Leader
start_fuzzer Leader -M build-instrumented
)

# Follower1 runs the ASAN build. The remaining followers alternate between the Debug and RelWithDebInfo builds.
echo "Creating followers..."
for i in $(seq $INST); do
	if [ 1 -eq "$i" ]; then
		build="build-instrumented-asan"
	elif [ 0 -eq $((i % 2)) ]; then
		build="build-instrumented-dbg"
	else
		build="build-instrumented"
	fi
	mkdir Follower"$i"
	# Running in sub-shell below to avoid "cd .." at end (prevents SC2103 warning from shellcheck)
	(
	cd Follower"$i"
	start_fuzzer Follower"$i" -S $build
	)
done

echo "Fuzzers are running..."
