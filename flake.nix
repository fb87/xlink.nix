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

      echo "bench-vda: write $dev size=64M bs=$bs"
      dd if=/dev/zero of="$dev" bs="$bs" count="$count"
      sync

      echo 3 > /proc/sys/vm/drop_caches

      echo "bench-vda: single read (cold cache)"
      dd if="$dev" of=/dev/null bs=64K count=1

      echo "bench-vda: read $dev size=64M bs=$bs"
      dd if="$dev" of=/dev/null bs="$bs" count="$count" iflag=direct
    '';

    xlink_fabric = pkgs.pkgsStatic.stdenv.mkDerivation {
      name = "xlink-fabric";
      src = ./src/backend;
      installPhase = ''
        mkdir -p $out/bin
        cp -f xlink-fabric $out/bin/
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
      modprobe dummy_hcd is_super_speed=1 || true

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

      /bin/xlink-fabric /dev/ffs-xlink dummy_udc.0 &

      sleep 2

      echo "--- USB devices ---"
      for dev in /sys/bus/usb/devices/*; do
        if [ -f "$dev/product" ]; then
          echo "  $(cat "$dev/idVendor" 2>/dev/null):$(cat "$dev/idProduct" 2>/dev/null) - $(cat "$dev/product" 2>/dev/null)"
        fi
      done
      ls -la /sys/bus/usb/devices/ || true

      mkdir -p /tmp
      dd if=/dev/zero of=/tmp/vusb-blk.img bs=1 count=0 seek=67108864

      modprobe virtio     || true
      modprobe virtio_rng || true
      modprobe virtio_blk || true
      sleep 1

      if grep -qw xlink.rng=1 /proc/cmdline; then
        ls /dev/hwrng || true
        dd if=/dev/hwrng bs=512 count=1 | od -A x -t x1
      fi

      ls /dev/vd* || true

      if grep -qw xlink.blk=1 /proc/cmdline; then
        /bin/bench-vda || true
      fi

      if grep -qw xlink.bench=1 /proc/cmdline; then
        poweroff -f || halt -f || true
      fi
    '';

    initrd = pkgs.runCommand "make-initrd" {} ''
      mkdir -p initrd/{dev,sys,proc,bin,sbin,etc/init.d}

      cp -f ${initrc} initrd/etc/init.d/rcS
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
        -append "console=ttyS0 root=/dev/ram0 rdinit=/linuxrc xlink.bench=1 xlink.rng=1 xlink.blk=1"
    '';

   in
   {
      packages.x86_64-linux = {
        inherit runvm benvm xlink_fabric;
        default = runvm;
      };
   };
}
