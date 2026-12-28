#!/vendor/bin/sh
# SPDX-License-Identifier: Apache-2.0

# Keep the vendor completion marker. CPU, interconnect and cooling policy
# belong to the kernel; do not replay the old scheduler or memory tuning.
exec /vendor/bin/setprop vendor.post_boot.parsed 1
