#!/bin/bash
# A step that fails stops the script with a non-zero exit, not a half toolchain.
set -e

# Find the root of the artifact
ROOT="$( cd "$( dirname "${BASH_SOURCE[0]}" )" >/dev/null 2>&1 && pwd )/../"

# This script deletes and unpacks inside opt/: through a symlinked opt it would do
# so in someone else's tree.
if [ -L "$ROOT/opt" ]; then
	echo "opt is a symlink to $(realpath "$ROOT/opt"): build the toolchain in a checkout with its own opt directory" >&2
	exit 1
fi

mkdir -p $ROOT/opt
pushd $ROOT/opt


touch $ROOT/opt/enable-toolchain



LLVM_VERSION=21.1.8

PREFIX_LLVM=$(realpath "$ROOT/opt/llvm")
PREFIX_GLLVM=$(realpath "$ROOT/opt/gllvm")



rm -f $ROOT/opt/enable-toolchain
echo "export PATH=$PREFIX_LLVM/bin:\$PATH" >> $ROOT/opt/enable-toolchain
echo "export LD_LIBRARY_PATH=$PREFIX_LLVM/lib:\$LD_LIBRARY_PATH" >> $ROOT/opt/enable-toolchain


echo "export PATH=$PREFIX_GLLVM/bin:\$PATH" >> $ROOT/opt/enable-toolchain
echo "export LD_LIBRARY_PATH=$PREFIX_GLLVM/lib:\$LD_LIBRARY_PATH" >> $ROOT/opt/enable-toolchain




if [ ! -f ${PREFIX_GLLVM}/bin/gclang ]; then

	mkdir -p ${PREFIX_GLLVM}
	# install go
	KERNEL=$(uname | tr '[:upper:]' '[:lower:]')

	case $(uname -m) in
		x86_64)
			ARCH=amd64
			;;
		arm)
			ARCH=arm64
			;;
		aarch64)
			ARCH=arm64
			;;
	esac

	wget -O go.tar.gz https://golang.google.cn/dl/go1.19.1.${KERNEL}-${ARCH}.tar.gz
	tar xvf go.tar.gz

	GOPATH=${PREFIX_GLLVM} GO111MODULE=off ${ROOT}/opt/go/bin/go get -v github.com/SRI-CSL/gllvm/cmd/...

	# The gllvm tools are self-contained binaries; the Go toolchain (~600 MB with
	# its archive) was only needed to build them.
	rm -rf go go.tar.gz

fi




# An opt/llvm of another version (e.g. the LLVM 16 older checkouts fetched) is
# replaced, not kept: the build needs exactly this one. A symlink (CI, a shared
# toolchain) is someone else's tree: never delete or install through it.
HAVE=""
if [ -f "${PREFIX_LLVM}/bin/clang" ]; then
	HAVE=$("${PREFIX_LLVM}/bin/clang" --version | sed -n 's/.*clang version \([0-9.]*\).*/\1/p' | head -n1)
	HAVE=${HAVE:-unknown}
fi
if [ "${HAVE}" != "${LLVM_VERSION}" ]; then
	if [ -L "$ROOT/opt/llvm" ] || [ "${PREFIX_LLVM}" != "$(realpath "$ROOT/opt")/llvm" ]; then
		echo "opt/llvm is a symlink to ${PREFIX_LLVM} (LLVM ${HAVE:-none}), need ${LLVM_VERSION}: point it at an LLVM ${LLVM_VERSION} tree or remove the link and rerun" >&2
		exit 1
	fi
	if [ -n "${HAVE}" ]; then
		echo "opt/llvm is LLVM ${HAVE}, need ${LLVM_VERSION}: replacing"
		rm -rf "$ROOT/opt/llvm"
	fi
fi

if [ ! -f "${PREFIX_LLVM}/bin/clang" ]; then
	mkdir -p ${PREFIX_LLVM}

	LLVM_FILE=""

	# Release binaries only for x86_64 Linux; elsewhere we build from source.
	if [ "$(uname)" == "Linux" ] && [ "$(uname -m)" == "x86_64" ]; then
		LLVM_FILE=LLVM-${LLVM_VERSION}-Linux-X64.tar.xz
	fi

	# LLVM_FILE=""

	if [ "${LLVM_FILE}" != "" ]; then

		if [ ! -f llvm-${LLVM_VERSION}.tar.xz ]; then
			wget -O llvm-${LLVM_VERSION}.tar.xz.part https://github.com/llvm/llvm-project/releases/download/llvmorg-${LLVM_VERSION}/$LLVM_FILE \
				|| { echo "downloading ${LLVM_FILE} failed" >&2; exit 1; }
			mv llvm-${LLVM_VERSION}.tar.xz.part llvm-${LLVM_VERSION}.tar.xz
		fi
		tar xf llvm-${LLVM_VERSION}.tar.xz --strip-components=1 -C ${PREFIX_LLVM}

	else
		echo "We have to compile LLVM from source on your platform..."
		sleep 4
		if [ ! -d llvm-project-${LLVM_VERSION}.src ]; then
			wget -O llvm.tar.xz https://github.com/llvm/llvm-project/releases/download/llvmorg-${LLVM_VERSION}/llvm-project-${LLVM_VERSION}.src.tar.xz
			tar xvf llvm.tar.xz
		fi
		pushd llvm-project-${LLVM_VERSION}.src
			mkdir -p build
			pushd build
				cmake ../llvm -G Ninja                                    \
					-DCMAKE_INSTALL_PREFIX=${PREFIX_LLVM}                        \
					-DCMAKE_BUILD_TYPE=Release                              \
					-DLLVM_ENABLE_PROJECTS="clang;clang-tools-extra;lld"      \
					-DLLVM_ENABLE_RUNTIMES="openmp;compiler-rt"             \
					-DLLVM_TARGETS_TO_BUILD="X86;AArch64;RISCV"
					# -DLLVM_ENABLE_LLD=True

				ninja install
			popd
		popd
	fi

	# Once LLVM is installed, drop what it was installed from: the downloaded
	# archive (~900 MB) and, for a source build, the source and build trees. Kept
	# when the install failed, so a re-run can pick up from them.
	if [ -f "${PREFIX_LLVM}/bin/clang" ]; then
		rm -rf llvm.tar.xz llvm-${LLVM_VERSION}.tar.xz* llvm-project-${LLVM_VERSION}.src
	fi



fi

if [ ! -f "${PREFIX_LLVM}/bin/clang" ] || [ ! -f "${PREFIX_GLLVM}/bin/gclang" ]; then
	echo "the toolchain is not complete: no ${PREFIX_LLVM}/bin/clang or ${PREFIX_GLLVM}/bin/gclang" >&2
	exit 1
fi
