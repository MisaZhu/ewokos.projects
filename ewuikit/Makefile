# EWUI Kit: standalone Tailwind-styled component set for Widget++
#   libs/ - libewuikit.a (headers staged into the SDK include tree)
#   demo/ - ewuiKitDemo showcase application
#   docs/ - component reference and usage guide
DIRS = libs demo

all: $(DIRS)

demo: libs

$(DIRS):
	@$(MAKE) -C $@

.PHONY: all clean $(DIRS)

clean:
	@for dir in $(DIRS); do \
		$(MAKE) -C $$dir clean; \
	done
