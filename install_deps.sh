#!/usr/bin/env bash
# kvstore 一键环境安装脚本
# 用法：在项目根目录执行  bash install_deps.sh
# 测试环境：Ubuntu 20.04 / 22.04 / 24.04
set -e

LIBURING_VERSION="liburing-2.5"
PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"

info()  { echo -e "\033[32m[INFO]\033[0m $*"; }
warn()  { echo -e "\033[33m[WARN]\033[0m $*"; }
error() { echo -e "\033[31m[ERROR]\033[0m $*"; exit 1; }

# 0. 检查系统
if ! command -v apt >/dev/null 2>&1; then
    error "本脚本仅支持 Ubuntu/Debian（apt）。其他系统请参考 README 手动安装依赖。"
fi
info "内核版本：$(uname -r)（io_uring 需要 5.4 及以上）"

# 1. 基础编译工具 + jemalloc
info "安装 build-essential、git、libjemalloc-dev ..."
sudo apt update
sudo apt install -y build-essential git libjemalloc-dev

# 2. liburing：源里有就用 apt，没有（如 Ubuntu 20.04）就源码编译
if [ -f /usr/include/liburing.h ] || [ -f /usr/local/include/liburing.h ]; then
    info "liburing 已安装，跳过"
elif apt-cache show liburing-dev >/dev/null 2>&1; then
    info "通过 apt 安装 liburing-dev ..."
    sudo apt install -y liburing-dev
else
    info "软件源中没有 liburing-dev，从源码编译 ${LIBURING_VERSION} ..."
    TMP_DIR="$(mktemp -d)"
    git clone --depth 1 --branch "${LIBURING_VERSION}" https://github.com/axboe/liburing.git "${TMP_DIR}/liburing"
    cd "${TMP_DIR}/liburing"
    ./configure --prefix=/usr
    make -j"$(nproc)"
    sudo make install
    sudo ldconfig
    cd "${PROJECT_DIR}"
    rm -rf "${TMP_DIR}"
fi

# 3. 协程子模块 NtyCo
cd "${PROJECT_DIR}"
if [ ! -f submodule/Makefile ]; then
    info "拉取子模块 NtyCo ..."
    git submodule update --init --recursive
fi
info "编译子模块 NtyCo ..."
make -C submodule
[ -f submodule/libntyco.a ] || error "submodule/libntyco.a 未生成，请检查上面的编译输出"

# 4. 编译主机
info "编译主机 kvstore ..."
make
[ -f kvstore ] || error "kvstore 编译失败"

info "全部完成！运行示例：./kvstore 2000 0   （0=快照模式，1=日志模式）"
