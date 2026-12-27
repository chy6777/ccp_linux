# CCP v2 / C99 / MySQL 8.0
CC      := gcc
CFLAGS  := -std=c99 -O2 -Wall -Wextra -Werror -Iinclude
OUT     := build
CORE    := src/tlv.c src/proto.c src/util.c src/net.c
HEADERS := $(wildcard include/*.h)
SRV     := $(CORE) src/store_mysql.c src/server.c
GUI     := $(CORE) src/gui_client.c

ifeq ($(OS),Windows_NT)
  EXE := .exe
  SOCKLIB := -lws2_32 -ladvapi32
  GUILIB := -lcomctl32 -lcomdlg32 -lgdi32 -mwindows
  GUI_TARGET := $(OUT)/gui_client$(EXE)
  MYSQL_INC ?= C:/Program Files/MySQL/MySQL Server 8.0/include
  MYSQL_DLL ?= C:/Program\ Files/MySQL/MySQL\ Server\ 8.0/lib/libmysql.dll
  MYSQL_DLL_PATH = $(subst \,,$(MYSQL_DLL))
  MYSQL_LIBDIR ?= build/mysql
  MYSQL_LIB := $(MYSQL_LIBDIR)/libmysql.a
  MYSQL_LINK := -L"$(MYSQL_LIBDIR)" -lmysql
  MYSQL_CFLAGS := -I"$(MYSQL_INC)"
  MYSQL_RUNTIME_STAMP := $(OUT)/mysql-runtime.stamp
else
  EXE :=
  SOCKLIB :=
  GUILIB :=
  # -std=c99 会定义 __STRICT_ANSI__，glibc 随即不再暴露 usleep/localtime_r/
  # gettimeofday/mkdir/fcntl/gethostbyname/fseeko 等 POSIX 声明，配合 -Werror 直接编译失败。
  # _DEFAULT_SOURCE 是 glibc 2.20 才有的名字；glibc 2.17（CentOS 7）只认 _BSD_SOURCE，
  # 而 fseeko/ftello 在两个版本里都挂在 __USE_XOPEN2K8 下，必须显式要 POSIX 2008。
  CFLAGS  += -D_DEFAULT_SOURCE -D_BSD_SOURCE -D_POSIX_C_SOURCE=200809L
  MYSQL_CONFIG := $(shell command -v mysql_config 2>/dev/null)
  ifneq ($(MYSQL_CONFIG),)
    MYSQL_INC  := $(shell $(MYSQL_CONFIG) --variable=pkgincludedir)
    MYSQL_RDIR := $(shell $(MYSQL_CONFIG) --variable=pkglibdir)
    MYSQL_LINK := $(shell $(MYSQL_CONFIG) --libs)
  else
    MYSQL_INC  ?= /usr/include/mysql
    MYSQL_RDIR ?= /usr/lib/x86_64-linux-gnu
    MYSQL_LINK := -L$(MYSQL_RDIR) -lmysqlclient
  endif
  MYSQL_CFLAGS := $(if $(MYSQL_INC),-I"$(MYSQL_INC)")
  MYSQL_LIBDIR :=
  # 只有当导入库真实存在时才作为依赖：发行版可能只装 libmysqlclient.so.21 而没有 .so 链接
  MYSQL_LIB := $(firstword $(wildcard $(MYSQL_RDIR)/libmysqlclient.so) $(wildcard $(MYSQL_RDIR)/libmysqlclient.a))
  MYSQL_RUNTIME_STAMP :=
  GUI_TARGET :=
  # 有 GTK3 开发包才构建 Linux 图形客户端，否则 make 只出服务端
  GTK_OK := $(shell pkg-config --exists gtk+-3.0 2>/dev/null && echo yes)
  ifeq ($(GTK_OK),yes)
    GTK_CFLAGS := $(shell pkg-config --cflags gtk+-3.0)
    GTK_LIBS := $(shell pkg-config --libs gtk+-3.0)
    ifneq ($(wildcard src/client_gtk.c),)
      GUI_TARGET := $(OUT)/ccp_client_gtk
    endif
  endif
endif

all: $(OUT)/server$(EXE) $(GUI_TARGET)

$(OUT):
	@mkdir -p $(OUT)

ifeq ($(OS),Windows_NT)
$(MYSQL_LIB): $(MYSQL_DLL)
	@mkdir -p $(MYSQL_LIBDIR)
	gendef - "$(MYSQL_DLL_PATH)" > $(MYSQL_LIBDIR)/libmysql.def
	dlltool -d $(MYSQL_LIBDIR)/libmysql.def -l $(MYSQL_LIB) -D libmysql.dll
endif

ifneq ($(strip $(MYSQL_RUNTIME_STAMP)),)
$(MYSQL_RUNTIME_STAMP): $(MYSQL_DLL) | $(OUT)
	cp "$(MYSQL_DLL_PATH)" $(OUT)/libmysql.dll
	@for src in "$(MYSQL_DLL_PATH)"; do \
		dll_dir=$${src%/*}; \
		for lib in libssl-3-x64.dll libcrypto-3-x64.dll; do \
			if [ -f "$$dll_dir/../bin/$$lib" ]; then cp "$$dll_dir/../bin/$$lib" $(OUT)/$$lib; fi; \
		done; \
	done
	touch $@
endif

$(OUT)/server$(EXE): $(SRV) $(HEADERS) $(MYSQL_LIB) $(MYSQL_RUNTIME_STAMP) | $(OUT)
	$(CC) $(CFLAGS) $(MYSQL_CFLAGS) $(SRV) -o $@ $(MYSQL_LINK) $(SOCKLIB)

$(OUT)/gui_client$(EXE): $(GUI) $(HEADERS) | $(OUT)
	$(CC) $(CFLAGS) $(GUI) -o $@ $(SOCKLIB) $(GUILIB) -pthread

$(OUT)/ccp_client_gtk: $(CORE) src/client_gtk.c $(HEADERS) | $(OUT)
	$(CC) $(CFLAGS) $(GTK_CFLAGS) $(CORE) src/client_gtk.c -o $@ $(GTK_LIBS) -pthread

gui: $(OUT)/gui_client$(EXE)

mysql-import-lib: $(MYSQL_LIB)

clean:
	@rm -rf $(OUT)

.PHONY: all gui mysql-import-lib clean
