#! /vendor/bin/sh
#=============================================================================
# Copyright (c) 2019-2021 Qualcomm Technologies, Inc.
# All Rights Reserved.
# Confidential and Proprietary - Qualcomm Technologies, Inc.
#=============================================================================

VENDOR_DIR="/vendor/lib/modules"
VENDOR_DLKM_DIR="/vendor_dlkm/lib/modules"

MODPROBE="/vendor/bin/modprobe"

# vendor modules partition could be /vendor/lib/modules or /vendor_dlkm/lib/modules
POSSIBLE_DIRS="${VENDOR_DLKM_DIR} ${VENDOR_DIR}"

for dir in ${POSSIBLE_DIRS} ;
do
	if [ ! -e ${dir}/modules.load ]; then
		continue
	fi
	if [ -e ${dir}/modules.blocklist ]; then
		blocklist_expr="$(sed -n -e 's/blocklist \(.*\)/\1/p' ${dir}/modules.blocklist | sed -e 's/-/_/g' -e 's/^/-e /')"
	else
		# Use pattern that won't be found in modules list so that all modules pass through grep below
		blocklist_expr="-e %"
	fi
	# Filter out modules in blocklist - we would see unnecessary errors otherwise
	load_modules=$(cat ${dir}/modules.load | grep -w -v ${blocklist_expr})
	# Load modules with bounded parallelism so a single failure never aborts the
	# rest of modules.load and module_mutex contention stays low during boot.
	max_jobs=8
	jobs_running=0
	for module in ${load_modules}; do
		${MODPROBE} -b -s -d ${dir} -a ${module} > /dev/null &
		jobs_running=$((jobs_running + 1))
		if [ "${jobs_running}" -ge "${max_jobs}" ]; then
			wait
			jobs_running=0
		fi
	done

	wait

	setprop vendor.all.modules.ready 1
	exit 0
done

exit 1
