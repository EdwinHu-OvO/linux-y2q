@echo -off
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Use with the file-based Shell on the same cache FAT32 filesystem.
%homefilesystem%
if exist \Linux\Image.efi then
  echo Starting y2q mainline Linux from cache FAT32...
  \Linux\Image.efi initrd=\Linux\initramfs.cpio.gz rdinit=/init root=PARTLABEL=userdata rootwait fw_devlink=off console=tty0 earlycon=efifb loglevel=7 ignore_loglevel printk.time=1 printk.devkmsg=on clk_ignore_unused pd_ignore_unused maxcpus=1 cpuidle.off=1 y2q.usb_debug=1 panic=5 oops=panic
  echo Linux returned to the EFI Shell. Read the EFI stub error above.
else
  echo Missing \Linux\Image.efi on the Shell filesystem.
endif
