CC ?= cc
PACKAGES = gtk4 libportal-gtk4 gstreamer-1.0 gstreamer-app-1.0 libpipewire-0.3
CFLAGS += -O2 -Wall -Wextra -Wno-deprecated-declarations $(shell pkg-config --cflags $(PACKAGES))
LDLIBS += $(shell pkg-config --libs $(PACKAGES))
ENGINE = capture.c capture.h portal_pipewire.c portal_pipewire.h encoding.c encoding.h
UI = main.c region_picker.c region_picker.h

waytake: $(UI) $(ENGINE)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

test-encoding: test_encoding.c encoding.c encoding.h
	$(CC) $(CFLAGS) -o $@ test_encoding.c encoding.c $(LDLIBS)

test-capture: test_capture.c $(ENGINE)
	$(CC) $(CFLAGS) -o $@ test_capture.c encoding.c $(LDLIBS)

test-screen-capture: test_screen_capture.c $(UI) $(ENGINE)
	$(CC) $(CFLAGS) -o $@ test_screen_capture.c portal_pipewire.c encoding.c $(LDLIBS)

.PHONY: check check-screen clean
check: test-encoding test-capture
	./test-encoding
	./test-capture

check-screen: test-screen-capture
	sh test_screen_capture.sh

clean:
	rm -f waytake test-encoding test-capture test-screen-capture
