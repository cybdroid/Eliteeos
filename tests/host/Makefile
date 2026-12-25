# Host-side tests for the kernel's crypto, X.509 and image code:  make -C tests/host
# (also run by `make test` in the top directory). Needs gcc and the openssl CLI.

K       := ../../kernel
OUT     := ../../build/tests
CFLAGS  := -O2 -w -fno-builtin -Ishim -I$(K)/include -I$(K)/crypto -include stdint.h -include stdbool.h \
           -include stddef.h -include strings.h
CRYPTO  := $(K)/crypto/sha2.c $(K)/crypto/aes.c $(K)/crypto/chacha.c $(K)/crypto/x25519.c \
           $(K)/crypto/bignum.c $(K)/crypto/ec.c $(K)/crypto/rsa.c

.PHONY: all run
all: run

$(OUT):
	@mkdir -p $@

$(OUT)/crypto_vectors: crypto_vectors.c $(CRYPTO) | $(OUT)
	@gcc $(CFLAGS) -o $@ $< $(K)/crypto/sha2.c $(K)/crypto/aes.c $(K)/crypto/chacha.c $(K)/crypto/pbkdf2.c

$(OUT)/vectors.h: gen_vectors.py | $(OUT)
	@cd $(OUT) && python3 $(CURDIR)/gen_vectors.py > vectors.h

$(OUT)/pubkey: pubkey.c $(OUT)/vectors.h $(CRYPTO)
	@gcc $(CFLAGS) -I$(OUT) -o $@ $< $(K)/crypto/sha2.c $(K)/crypto/x25519.c $(K)/crypto/bignum.c $(K)/crypto/ec.c $(K)/crypto/rsa.c

$(OUT)/roots: roots.c $(K)/net/x509.c $(CRYPTO) | $(OUT)
	@gcc $(CFLAGS) -o $@ $< $(K)/net/x509.c $(K)/crypto/sha2.c $(K)/crypto/bignum.c $(K)/crypto/ec.c $(K)/crypto/rsa.c

$(OUT)/x509_chain: x509_chain.c $(K)/net/x509.c $(CRYPTO) | $(OUT)
	@gcc $(CFLAGS) -o $@ $< $(K)/net/x509.c $(K)/crypto/sha2.c $(K)/crypto/bignum.c $(K)/crypto/ec.c $(K)/crypto/rsa.c

# the Realtek driver against a software model of the chip (it has no emulator)
$(OUT)/r8169_host.c: $(K)/net/nic/r8169.c | $(OUT)
	@sed 's#"../netdev.h"#"netdev.h"#' $< > $@

$(OUT)/decomp_test: decomp_test.c $(K)/lib/decomp.c | $(OUT)
	@gcc -O2 -w -fno-builtin -Ishim -I$(K)/include -include stdint.h -include stdbool.h -include stddef.h -include strings.h -o $@ $< $(K)/lib/decomp.c

$(OUT)/rtl_model: rtl_model.c $(OUT)/r8169_host.c rtlshim/*.h | $(OUT)
	@gcc -O1 -g -w -Irtlshim -include stdint.h -o $@ rtl_model.c $(OUT)/r8169_host.c

# the page engine of the browser with the real fonts; -Wa,-I lets fonts.S find them
ENGINE  := $(K)/apps/web/dom.c $(K)/apps/web/css.c $(K)/apps/web/layout.c $(K)/gfx/gfx.c $(K)/gfx/font.c

$(OUT)/web_test: web_test.c $(ENGINE) $(K)/apps/web/internal.h $(K)/apps/web/web.h $(K)/gfx/fonts.S | $(OUT)
	@mkdir -p $(OUT)/web.o && for f in $(ENGINE); do \
	    gcc -O1 -g -w -fsanitize=address,undefined -fno-builtin -I$(K)/include -include stdint.h -include stdbool.h \
	        -include stddef.h -include strings.h -c $$f -o $(OUT)/web.o/$$(basename $$f .c).o || exit 1; done
	@gcc -O1 -g -w -fsanitize=address,undefined -I$(K)/include -Wa,-I../.. -o $@ $< $(OUT)/web.o/*.o $(K)/gfx/fonts.S -lm

run: $(OUT)/web_test $(OUT)/crypto_vectors $(OUT)/pubkey $(OUT)/roots $(OUT)/x509_chain $(OUT)/rtl_model $(OUT)/decomp_test
	@echo "== page engine of the browser" && ASAN_OPTIONS=detect_leaks=0 $(OUT)/web_test
	@echo "== symmetric crypto" && $(OUT)/crypto_vectors | tail -1
	@echo "== public key crypto" && $(OUT)/pubkey | tail -1
	@echo "== root certificates" && $(OUT)/roots ../../root/etc/ssl/certs/ca-bundle.pem | tail -1
	@echo "== certificate chains" && mkdir -p $(OUT)/pki && cd $(OUT)/pki && sh $(CURDIR)/mkpki.sh >/dev/null 2>&1 && ../x509_chain | tail -1
	@echo "== Realtek driver against a device model" && $(OUT)/rtl_model | tail -1
	@echo "== gzip, xz and zstd decoders" && SRC=$(CURDIR)/../.. sh $(CURDIR)/decomp_run.sh $(abspath $(OUT)/decomp_test) $(abspath $(OUT)/decomp) | tail -1
