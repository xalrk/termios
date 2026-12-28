#!/bin/sh
# Everyday programs on files with extended attributes, inside the guest.
t() { name=$1; shift; if out=$("$@" 2>&1); then echo "ok   $name: $out" | head -5; else echo "BAD  $name ($?): $out" | head -8; fi; }
cd /root && rm -rf w && mkdir w && cd w
echo data > f; mkdir d; ln -s f l
t setfattr setfattr -n user.k -v v f
t trusted setfattr -n trusted.t -v root f
t dir setfattr -n user.d -v d d
t getfattr getfattr -d -m - f
t cp-a sh -c 'cp -a f f2 && getfattr -d -m - f2'
t cp-xattr sh -c 'cp --preserve=all f f3 && getfattr -n user.k f3'
t mv-to-tmpfs sh -c 'mkdir -p /mnt/t && mount -t tmpfs tmpfs /mnt/t && mv f3 /mnt/t/ && getfattr -d -m - /mnt/t/f3'
t mv-back sh -c 'mv /mnt/t/f3 . && getfattr -d -m - f3 && umount /mnt/t'
t tar sh -c 'mkdir out && tar --xattrs --xattrs-include="*" -cf a.tar f d l && tar --xattrs --xattrs-include="*" -C out -xf a.tar && getfattr -d -m - out/f out/d'
t rsync sh -c 'mkdir rs && rsync -aX f d l rs/ && getfattr -d -m - rs/f rs/d'
t rsync-A sh -c 'rsync -aAX f rs2/'
t ls ls -la
t getfacl getfacl f
echo "-- capabilities"
cp /bin/true c
setcap cap_net_raw+ep c; echo "setcap exit $?"
getcap c; echo "getcap exit $?"
if [ -f /pkg/ping.deb ]; then
  t dpkg dpkg -i /pkg/*.deb; ls -l /usr/bin/ping; getcap /usr/bin/ping
fi
if [ -f /etc/alpine-release ]; then
  apk add iputils-ping; echo "apk exit $?"; ls -l /usr/bin/ping /bin/ping; getcap $(command -v ping); apk audit --system 2>&1 | head; echo "audit $?"
  apk fix iputils-ping; echo "apk fix exit $?"
fi
