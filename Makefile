
CC = gcc
LD = ld
NASM = nasm

CFLAGS = -m32 -ffreestanding -fno-builtin -fno-pic -fno-pie \
         -fno-stack-protector -fno-asynchronous-unwind-tables \
         -fno-tree-loop-distribute-patterns -mgeneral-regs-only \
         -O2 -Wall -Iinclude

USER_CFLAGS = -m32 -ffreestanding -fno-builtin -fno-pic -fno-pie \
         -fno-stack-protector -fno-asynchronous-unwind-tables \
         -O2 -Wall

CXX = g++

CXXFLAGS = -m32 -ffreestanding -fno-builtin -fno-pic -fno-pie \
         -fno-exceptions -fno-rtti -fno-use-cxa-atexit \
         -fno-stack-protector -mgeneral-regs-only \
         -O2 -Wall -Iinclude -fno-threadsafe-statics \
         -fno-asynchronous-unwind-tables

LDFLAGS = -m elf_i386 --oformat binary

# 256 sectors * 512 bytes -- must match KERNEL_SECTORS in boot/stage2.asm
KERNEL_MAX = 131072

all: os.img

boot.bin: boot/boot.asm
	nasm -f bin $< -o $@

stage2.bin: boot/stage2.asm
	nasm -f bin $< -o $@

entry.o: entry.asm
	$(NASM) -f elf32 $< -o $@

kernel.o: kernel.c $(wildcard include/*/*.h)
	$(CC) $(CFLAGS) -c $< -o $@

kernel/%.o: kernel/%.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

serial.o: kernel/drivers/serial.c include/drivers/serial.h
	$(CC) $(CFLAGS) -c $< -o $@

kernel.bin: entry.o kernel.o serial.o kernel/drivers/ata.o kernel/storage/BlockDevice.o kernel/cpu/gdt.o kernel/cpu/idt.o kernel/cpu/usermode.o kernel/process/syscall.o kernel/process/ProcessManager.o kernel/memory/AddressSpace.o kernel/fs/VFS.o kernel/fs/RamFS.o kernel/fs/FAT16.o kernel/fs/ISO9660.o kernel/fs/Ext2.o linker.ld kernel/process/ELF.o
	$(LD) $(LDFLAGS) -T linker.ld -o kernel.bin entry.o kernel.o serial.o kernel/drivers/ata.o kernel/storage/BlockDevice.o kernel/cpu/gdt.o kernel/cpu/idt.o kernel/cpu/usermode.o kernel/process/syscall.o kernel/process/ProcessManager.o kernel/memory/AddressSpace.o kernel/fs/VFS.o kernel/fs/RamFS.o kernel/fs/FAT16.o kernel/fs/ISO9660.o kernel/fs/Ext2.o kernel/process/ELF.o
	@test $$(wc -c < kernel.bin) -le $(KERNEL_MAX) || { echo "ERROR: kernel.bin is bigger than KERNEL_MAX; raise KERNEL_SECTORS in boot/stage2.asm and KERNEL_MAX here"; exit 1; }

kernel/cpu/gdt.o: kernel/cpu/gdt.c include/cpu/gdt.h
	$(CC) $(CFLAGS) -c kernel/cpu/gdt.c -o kernel/cpu/gdt.o

kernel/cpu/idt.o: kernel/cpu/idt.c include/cpu/idt.h
	$(CC) $(CFLAGS) -c kernel/cpu/idt.c -o $@

kernel/drivers/ata.o: kernel/drivers/ata.c include/drivers/ata.h
	$(CC) $(CFLAGS) -c $< -o $@

kernel/fs/FAT16.o: kernel/fs/FAT16.cpp include/fs/fat16.h include/fs/vfs.h include/storage/block_device.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

kernel/fs/ISO9660.o: kernel/fs/ISO9660.cpp include/fs/iso9660.h include/fs/vfs.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

kernel/fs/Ext2.o: kernel/fs/Ext2.cpp include/fs/ext2.h include/fs/vfs.h include/storage/block_device.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

kernel/process/syscall.o: kernel/process/syscall.c include/process/syscall.h
	$(CC) $(CFLAGS) -c $< -o $@

kernel/process/ProcessManager.o: kernel/process/ProcessManager.cpp include/process/process.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

kernel/process/ELF.o: kernel/process/ELF.cpp include/process/elf.h include/fs/vfs.h include/memory/address_space.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

kernel/memory/AddressSpace.o: kernel/memory/AddressSpace.cpp include/memory/address_space.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

kernel/cpu/usermode.o: kernel/cpu/usermode.asm
	nasm -f elf32 $< -o $@

kernel/storage/BlockDevice.o: kernel/storage/BlockDevice.cpp include/storage/block_device.h include/drivers/ata.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

kernel/fs/VFS.o: kernel/fs/VFS.cpp include/fs/vfs.h include/fs/ramfs.h include/fs/fat16.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

kernel/fs/RamFS.o: kernel/fs/RamFS.cpp include/fs/ramfs.h include/fs/vfs.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

user/init.o: user/init.c
	$(CC) $(USER_CFLAGS) -c $< -o $@

user/init.elf: user/init.o user/linker.ld
	$(LD) -m elf_i386 -T user/linker.ld -o $@ user/init.o

os.img: boot.bin stage2.bin kernel.bin
	cat boot.bin stage2.bin kernel.bin > $@
	truncate -s 1M $@

# 16 MB FAT16 volume (needs dosfstools + mtools). Delete data.img to regenerate.
data.img: user/init.elf
	rm -f $@
	mkfs.fat -F 16 -C $@ 16384
	mcopy -i $@ test.txt ::TEST.TXT
	mcopy -i $@ user/init.elf ::INIT.ELF

# 8 MB ext2 volume with a few test files (needs e2fsprogs). Delete ext2.img to regenerate.
ext2.img:
	mkdir -p ext2-root/docs
	echo "Hello from ext2!" > ext2-root/hello.txt
	echo "Nested file on ext2." > ext2-root/docs/notes.txt
	mke2fs -q -t ext2 -b 1024 -d ext2-root $@ 8M

run: os.img data.img ext2.img parallax.iso
	qemu-system-i386 \
		-drive file=os.img,format=raw,if=ide,index=0 \
		-drive file=data.img,format=raw,if=ide,index=1 \
		-drive file=parallax.iso,media=cdrom,format=raw,if=ide,index=2 \
		-drive file=ext2.img,format=raw,if=ide,index=3

clean:
	rm -f *.bin *.o kernel/cpu/*.o kernel/process/*.o kernel/memory/*.o kernel/fs/*.o kernel/drivers/*.o kernel/storage/*.o os.img user/*.o user/*.elf

.PHONY: all run clean
