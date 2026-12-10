#!/bin/bash
# Called by build.ps1 after the SDP environment is loaded: runs mkqnximage in vm/.
#   build.sh <this folder> <public key>      (Windows paths with forward slashes)
set -e
here="$1"
key="$2"
target="${QNX_TARGET//\\//}"
cd "$here/vm"
# mkqnximage authorizes the key for root only; memgov's scripts also log in as qnxuser (uid 1000).
mkdir -p local/snippets
printf '%s\n' '# local/snippets/data_files.custom (written by build.sh)' \
    "[uid=1000 gid=1000 perms=0600] home/qnxuser/.ssh/authorized_keys=$key" > local/snippets/data_files.custom
# pkgs/ comes first: it holds startup-qemu-virt and devb-virtio, which the SDP lacks for this target.
mkqnximage --type=qemu --arch=aarch64le --hostname=qnx-arm --ram=2G --ip=dhcp \
    --ssh-ident="$key" --repos="$here/pkgs/target/qnx;$target" --clean --build
