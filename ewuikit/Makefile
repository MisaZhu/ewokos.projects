# EWUI Kit: standalone Tailwind-styled component set for Widget++
#   libs/ - libewuikit.a (headers staged into the SDK include tree)
#   apps/ - ewuiKitDemo showcase application
#   docs/ - component reference and usage guide
DIRS = libs apps

all: $(DIRS)

apps: libs

$(DIRS):
	@$(MAKE) -C $@

.PHONY: all clean $(DIRS)

clean:
	@for dir in $(DIRS); do \
		$(MAKE) -C $$dir clean; \
	done
