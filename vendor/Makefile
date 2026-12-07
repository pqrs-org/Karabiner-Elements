.PHONY: update build clean

update:
	git submodule update --init --remote --checkout -- vendor-package-manager
	node vendor-package-manager/src/cli.ts vendor

build:
	$(MAKE) -C duktape-src

clean:
	$(MAKE) -C duktape-src clean
