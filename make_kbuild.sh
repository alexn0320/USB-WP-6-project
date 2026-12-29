#!/bin/bash

set -Eeuxo pipefail
IFS=$'\n'

# Configure and fully build the kernel tree in kbuild/, with any extra make
# arguments given. A full build (not just modules_prepare) also writes
# Module.symvers, the list of symbols the kernel exports, so modpost can check
# the symbols a module uses, as with a distribution's headers package.
function build_kernel() {
	pushd kbuild

	make "$@" olddefconfig
	make "$@" -j"$(nproc)"

	popd
}

# Install the given packages, after checking that this Ubuntu has them all.
function install_packages() {
	for package in "$@"; do
		if ! apt-cache show "${package}" > /dev/null 2>&1; then
			echo "This Ubuntu has no ${package} package, which is needed to build modules for the running kernel." >&2
			exit 1
		fi
	done
	sudo apt-get install --yes "$@"
}

# Print the major version of the GCC which built the kernel with the given
# configuration (the text of its .config), or stop if it was not GCC.
function kernel_gcc_major() {
	if ! grep --quiet '^CONFIG_CC_IS_GCC=y' <<< "$1"; then
		echo "The running kernel was not built with GCC." >&2
		exit 1
	fi
	gcc_version="$(sed --quiet 's/^CONFIG_GCC_VERSION=//p' <<< "$1")"
	echo "$((gcc_version / 10000))"
}

# The tools which building a whole kernel needs, besides the compiler.
kernel_build_packages=(git make bc bison flex libc6-dev libssl-dev libelf-dev pahole cpio kmod)

function make_orb() {
	install_packages "${kernel_build_packages[@]}" clang lld llvm xz-utils

	kernel_version="$(uname --kernel-release | cut --delimiter - --fields 1)"
	git clone --depth 1 --branch "v${kernel_version}" https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git kbuild

	zcat /proc/config.gz > kbuild/.config
	# OrbStack's /proc/config.gz is only part of the kernel's configuration.
	# olddefconfig gives every option it leaves out its default, which is off
	# for CONFIG_USB, although the running kernel has the USB core built in.
	# Without it, Module.symvers has no USB symbols, and USB drivers (lab 9)
	# fail in modpost.
	kbuild/scripts/config --file kbuild/.config --enable USB
	build_kernel LLVM=1

	# Apply the custom header patches
	tar xf /sys/kernel/kheaders.tar.xz -C kbuild .
}

function make_wsl() {
	# Build with the GCC major version Microsoft built the running kernel
	# with, which is usually older than Ubuntu's default GCC.
	gcc_major="$(kernel_gcc_major "$(zcat /proc/config.gz)")"
	install_packages "${kernel_build_packages[@]}" "gcc-${gcc_major}" "g++-${gcc_major}"

	kernel_version="$(uname --kernel-release | cut --delimiter - --fields 1)"
	git clone --depth 1 --branch "linux-msft-wsl-${kernel_version}" https://github.com/microsoft/WSL2-Linux-Kernel.git kbuild

	zcat /proc/config.gz > kbuild/.config
	kbuild/scripts/config --file kbuild/.config --disable LOCALVERSION_AUTO
	kbuild/scripts/config --file kbuild/.config --disable WERROR

	# WSL does not supply its default modules with a custom kernel. Build
	# USB and the USB/IP client into the image so usbipd can attach the
	# board in Lab 9.
	kbuild/scripts/config --file kbuild/.config \
		--enable USB --enable USBIP_CORE --enable USBIP_VHCI_HCD

	# The host tools are built with the old GCC too, against Ubuntu's newer C
	# library, which needs -Wno-error=discarded-qualifiers.
	build_kernel LOCALVERSION= CC="gcc-${gcc_major}" HOSTCC="gcc-${gcc_major}" HOSTCXX="g++-${gcc_major}" \
		HOSTCFLAGS="-Wno-error=discarded-qualifiers"

	# Microsoft's kernel does not load modules built here, so WSL must start
	# the kernel which was just built. Copy it to the Windows user folder,
	# where .wslconfig can point to it.
	if [[ "$(uname --machine)" == "aarch64" ]]; then
		image="kbuild/arch/arm64/boot/Image"
	else
		image="kbuild/arch/x86/boot/bzImage"
	fi
	win_home="$(cd /mnt/c && cmd.exe /c 'echo %USERPROFILE%' 2> /dev/null | tr --delete '\r')" || win_home=""

	set +x
	if [[ -n "${win_home}" ]]; then
		cp "${image}" "$(wslpath "${win_home}")/wsl-lab-kernel"
		kernel_path="$(sed 's/\\/\\\\/g' <<< "${win_home}")\\\\wsl-lab-kernel"
		echo
		echo "The kernel is in ${win_home}\\wsl-lab-kernel. Add these lines to ${win_home}\\.wslconfig:"
	else
		kernel_path="C:\\\\Users\\\\<your user>\\\\wsl-lab-kernel"
		echo
		echo "Copy ${PWD}/${image} to your Windows user folder as wsl-lab-kernel, and add these lines to .wslconfig there:"
	fi
	echo
	echo "[wsl2]"
	echo "kernel=${kernel_path}"
	echo
	echo "Then run wsl --shutdown in Windows PowerShell, and open the terminal again."
}

# Ubuntu installed on a PC: its kernel headers package is a ready build tree.
function make_linux() {
	config_file="/boot/config-$(uname -r)"
	if [[ ! -f "${config_file}" ]]; then
		echo "${config_file} is missing: the running kernel is not one of Ubuntu's." >&2
		exit 1
	fi
	gcc_major="$(kernel_gcc_major "$(cat "${config_file}")")"
	install_packages "linux-headers-$(uname -r)" make pahole kmod "gcc-${gcc_major}"

	ln -s "/lib/modules/$(uname -r)/build" kbuild
}

os_id="$(. /etc/os-release && echo "${ID}")"
if [[ "${os_id}" != "ubuntu" ]]; then
	echo "Only Ubuntu is supported, and this is ${os_id}." >&2
	exit 1
fi
sudo apt-get update

if [[ "$(uname -r)" == *"orbstack"* ]]; then
	make_orb
elif [[ "$(uname -r)" == *"microsoft"* || "$(uname -r)" == *"WSL"* ]]; then
	make_wsl
else
	make_linux
fi
