{
  description = "xlink-bus: VirtIO over USB / AXI";

  inputs = {
    nixpkgs.url = "github:nixos/nixpkgs?ref=nixos-unstable";
  };

  outputs = { self, nixpkgs }:
  let
    pkgs = import nixpkgs { system = "x86_64-linux"; };

    bench-vda = pkgs.writeScript "bench-vda" ''
      #!/bin/sh
      set -eu

      dev="''${1:-/dev/vda}"
      bs="64K"
      count="1024"

      if [ ! -b "$dev" ]; then
        echo "bench-vda: block device not found: $dev" >&2
        exit 1
      fi

      echo "=== xlink-bus block benchmark ==="
      echo "Device: $dev"
      echo "Total:  64 MB (bs=$bs count=$count)"
      echo

      echo "--- Sequential write test ---"
      dd if=/dev/zero of="$dev" bs="$bs" count="$count" 2>&1
      sync

      echo 3 > /proc/sys/vm/drop_caches

      echo "--- Sequential read test (cold cache, direct I/O) ---"
      dd if="$dev" of=/dev/null bs="$bs" count="$count" iflag=direct 2>&1
      echo
      echo "=== benchmark complete ==="
    '';

    xlink_fabric = pkgs.pkgsStatic.stdenv.mkDerivation {
      name = "xlink-fabric";
      src = ./src/backend;
      installPhase = ''
        mkdir -p $out/bin
        cp -f xlink-fabric $out/bin/
      '';
    };

    xlink_usb_module = let
      linux = pkgs.linuxPackages_latest;
    in linux.stdenv.mkDerivation rec {
      name = "xlink-usb-module";
      src = ./src/frontend;
      KVER = "${linux.kernel.modDirVersion}";
      KDIR = "${linux.kernel.dev}/lib/modules/${KVER}/build";
      buildPhase = ''
        make KDIR=$KDIR
      '';
      installPhase = ''
        mkdir -p $out
        cp xlink.ko $out/
      '';
    };

    initrc = pkgs.writeScript "make-initrc" ''
      #!/bin/sh

      set -x

      mount -t proc none /proc
      mount -t sysfs none /sys
      mount -t devtmpfs none /dev

      # USB gadget via FunctionFS
      modprobe udc_core       || true
      modprobe libcomposite   || true
      modprobe dummy_hcd || true

      mount -t configfs none /sys/kernel/config 2>/dev/null || true

      mkdir -p /sys/kernel/config/usb_gadget/g1
      echo 0x1d6b > /sys/kernel/config/usb_gadget/g1/idVendor
      echo 0x0104 > /sys/kernel/config/usb_gadget/g1/idProduct

      mkdir -p /sys/kernel/config/usb_gadget/g1/strings/0x409
      echo "Linux"      > /sys/kernel/config/usb_gadget/g1/strings/0x409/manufacturer
      echo "xlink-bus"  > /sys/kernel/config/usb_gadget/g1/strings/0x409/product

      mkdir -p /sys/kernel/config/usb_gadget/g1/functions/ffs.usb0

      mkdir -p /sys/kernel/config/usb_gadget/g1/configs/c.1
      mkdir -p /sys/kernel/config/usb_gadget/g1/configs/c.1/strings/0x409
      echo "xlink" > /sys/kernel/config/usb_gadget/g1/configs/c.1/strings/0x409/configuration

      ln -sf /sys/kernel/config/usb_gadget/g1/functions/ffs.usb0 \
             /sys/kernel/config/usb_gadget/g1/configs/c.1/ffs.usb0

      mkdir -p /dev/ffs-xlink
      mount -t functionfs usb0 /dev/ffs-xlink 2>/dev/null || true

      echo "--- both rng + blk devices enabled ---"

      XLINK_FABRIC_OPTS=""
      if ! grep -qw xlink.bench=1 /proc/cmdline; then
        XLINK_FABRIC_OPTS="--verbose"
      fi

      /bin/xlink-fabric /dev/ffs-xlink dummy_udc.0 $XLINK_FABRIC_OPTS &

      sleep 2

      echo "--- USB devices ---"
      for dev in /sys/bus/usb/devices/*; do
        if [ -f "$dev/product" ]; then
          echo "  $(cat "$dev/idVendor" 2>/dev/null):$(cat "$dev/idProduct" 2>/dev/null) - $(cat "$dev/product" 2>/dev/null)"
        fi
      done
      ls -la /sys/bus/usb/devices/ || true

      echo "--- Loading virtio core before xlink.ko ---"
      modprobe virtio              || true
      modprobe virtio_ring         || true

      echo "--- Loading xlink.ko (USB host + virtio transport) ---"
      insmod /xlink.ko || true
      sleep 1
      ls -la /dev/xlink-usb 2>/dev/null && echo "xlink: /dev/xlink-usb created" || true

      echo "--- Loading virtio drivers ---"
      modprobe virtio_blk || true
      modprobe virtio_rng  || true
      sleep 1
      echo "--- virtio devices ---"
      ls -la /sys/bus/virtio/devices/ 2>/dev/null || echo "(no virtio devices)"
      dmesg | grep -i xlink-virtio || true
      ls /dev/vd* 2>/dev/null && echo "(vd* present)" || echo "(no vd devices)"
      ls /dev/hwrng 2>/dev/null && echo "(hwrng present)" || echo "(no hwrng)"

      if grep -qw xlink.rng=1 /proc/cmdline; then
        ls /dev/hwrng || true
        dd if=/dev/hwrng bs=512 count=1 | od -A x -t x1
      fi

      if grep -qw xlink.blk=1 /proc/cmdline; then
        /bin/bench-vda /dev/vda || true
      fi

      if grep -qw xlink.bench=1 /proc/cmdline; then
        poweroff -f || halt -f || true
      fi
    '';

    initrd = pkgs.runCommand "make-initrd" {} ''
      mkdir -p initrd/{dev,sys,proc,bin,sbin,etc/init.d}

      cp -f ${initrc} initrd/etc/init.d/rcS
      cp -f ${xlink_usb_module}/xlink.ko initrd/
      cp -f ${bench-vda} initrd/bin/bench-vda
      cp -f ${xlink_fabric}/bin/xlink-fabric initrd/bin/

      ${pkgs.rsync}/bin/rsync -av ${pkgs.pkgsStatic.busybox}/* initrd/
      ${pkgs.rsync}/bin/rsync -av ${pkgs.linuxPackages_latest.kernel.modules}/lib initrd/

      KVER=$(ls initrd/lib/modules/ | head -1)
      chmod u+w initrd/lib/modules/$KVER
      mkdir -p initrd/lib/modules/$KVER/extra
      chmod u+w initrd/lib/modules/$KVER/extra

      rm -f initrd/default.script

      ${pkgs.kmod}/bin/depmod -b $PWD/initrd "$KVER"

      (cd initrd; find . -print0 | \
                  ${pkgs.cpio}/bin/cpio --null -ov --owner=0:0 --format=newc | \
                  ${pkgs.gzip}/bin/gzip -9 > $out)
    '';

    runvm = pkgs.writeShellScriptBin "runvm" ''
      kvm_opts="-cpu max"
      [ -w /dev/kvm ] && kvm_opts="-enable-kvm -cpu host"

      ${pkgs.qemu}/bin/qemu-system-x86_64 -nographic -m 1G -smp 2 $kvm_opts \
        -kernel ${pkgs.linuxPackages_latest.kernel}/bzImage \
        -initrd ${initrd} \
        -append "console=ttyS0 root=/dev/ram0 rdinit=/linuxrc"
    '';

    benvm = pkgs.writeShellScriptBin "benvm" ''
      kvm_opts="-cpu max"
      [ -w /dev/kvm ] && kvm_opts="-enable-kvm -cpu host"

      ${pkgs.qemu}/bin/qemu-system-x86_64 -nographic -m 1G -smp 2 $kvm_opts \
        -kernel ${pkgs.linuxPackages_latest.kernel}/bzImage \
        -initrd ${initrd} \
        -append "console=ttyS0 root=/dev/ram0 rdinit=/linuxrc xlink.blk=1 xlink.bench=1"
    '';

    rngvm = pkgs.writeShellScriptBin "rngvm" ''
      kvm_opts="-cpu max"
      [ -w /dev/kvm ] && kvm_opts="-enable-kvm -cpu host"

      ${pkgs.qemu}/bin/qemu-system-x86_64 -nographic -m 1G -smp 2 $kvm_opts \
        -kernel ${pkgs.linuxPackages_latest.kernel}/bzImage \
        -initrd ${initrd} \
        -append "console=ttyS0 root=/dev/ram0 rdinit=/linuxrc xlink.rng=1 xlink.bench=1"
    '';

   in
   {
      packages.x86_64-linux = {
        inherit runvm benvm rngvm xlink_fabric xlink_usb_module;
        default = runvm;
      };
   };
}
