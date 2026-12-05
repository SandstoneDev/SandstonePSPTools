PSP_CONFIG := $(shell command -v psp-config 2>/dev/null)

.PHONY: all debug demo profiler profiler-demo gesamp-validate clean

all: demo profiler-demo gesamp-validate

debug:
	@test -n "$(PSP_CONFIG)" || { echo "Add PSPDEV/bin to PATH first."; exit 1; }
	$(MAKE) -C lib
	$(MAKE) -C prx

demo: debug
	$(MAKE) -C examples/debug-demo
	mkdir -p dist/SANDSTONEDEBUG
	cp examples/debug-demo/EBOOT.PBP prx/sdbg.prx dist/SANDSTONEDEBUG/

profiler:
	@test -n "$(PSP_CONFIG)" || { echo "Add PSPDEV/bin to PATH first."; exit 1; }
	$(MAKE) -C profiler

profiler-demo: profiler
	$(MAKE) -C examples/profiler-demo
	mkdir -p dist/SANDSTONEPROFILER
	cp examples/profiler-demo/EBOOT.PBP dist/SANDSTONEPROFILER/

gesamp-validate: profiler
	$(MAKE) -C examples/gesamp-validate
	mkdir -p dist/GESAMPV
	cp examples/gesamp-validate/EBOOT.PBP dist/GESAMPV/

clean:
	$(MAKE) -C examples/gesamp-validate clean
	rm -f dist/GESAMPV/EBOOT.PBP
	$(MAKE) -C examples/profiler-demo clean
	$(MAKE) -C profiler clean
	rm -f dist/SANDSTONEPROFILER/EBOOT.PBP
	$(MAKE) -C examples/debug-demo clean
	$(MAKE) -C prx clean
	$(MAKE) -C lib clean
	rm -f dist/SANDSTONEDEBUG/EBOOT.PBP dist/SANDSTONEDEBUG/sdbg.prx
