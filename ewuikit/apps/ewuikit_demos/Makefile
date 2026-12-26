# EWUI Kit demo applications (installed to /apps/ewuikit_demos/<app>):
#   tailwindDemo   minimal Tailwind + EWUI demo
#   widgetGallery  core Widget++ controls overview
#   widgetLab      22 core controls interactive reference (preview/code/docs)
#   markdownDemo   Markdown widget showcase
#   ewuiKitDemo    EWUI Kit 59-component showcase (links libewuikit.a)
DIRS = tailwindDemo widgetGallery widgetLab markdownDemo ewuiKitDemo

all: $(DIRS)

$(DIRS):
	@$(MAKE) -C $@

.PHONY: all clean $(DIRS)

clean:
	@for dir in $(DIRS); do \
		$(MAKE) -C $$dir clean; \
	done
