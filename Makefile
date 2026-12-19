.PHONY: all sysmodule app clean release test

VERSION := 3.2.0
DIST    := release

all: sysmodule app

sysmodule:
	@$(MAKE) -C sysmodule -j$$(nproc)

app:
	@$(MAKE) -C app -j$$(nproc)

test:
	@gcc -Wall -Wextra -Werror -Icommon tests/test_live_ctrl.c -o /tmp/test_live_ctrl && /tmp/test_live_ctrl
	@rm -f /tmp/test_live_ctrl

release: all
	@rm -rf $(DIST)
	@mkdir -p $(DIST)/sd/atmosphere/contents/420000000000c000/flags
	@mkdir -p $(DIST)/sd/switch/SwitchStudio
	@cp sysmodule/sys-studio.nsp $(DIST)/sd/atmosphere/contents/420000000000c000/exefs.nsp
	@cp sysmodule/mitm.lst       $(DIST)/sd/atmosphere/contents/420000000000c000/mitm.lst
	@cp sysmodule/toolbox.json   $(DIST)/sd/atmosphere/contents/420000000000c000/toolbox.json
	@touch                       $(DIST)/sd/atmosphere/contents/420000000000c000/flags/boot2.flag
	@cp app/SwitchStudio.nro     $(DIST)/sd/switch/SwitchStudio/SwitchStudio.nro
	@echo "Release staging tree ready in $(DIST)/sd/"

clean:
	@$(MAKE) -C sysmodule clean
	@$(MAKE) -C app clean
	@rm -rf $(DIST)
