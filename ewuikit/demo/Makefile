# Demo applications:
#   tailwindDemo   minimal Tailwind + EWUI demo
#   widgetGallery  core Widget++ controls overview
#   widgetLab      22 core controls interactive reference (preview/code/docs)
#   markdownDemo   Markdown widget showcase
#   ewuiKitDemo    EWUI Kit 59-component showcase (links libewuikit.a)
#   gomoku         Gomoku (five in a row) against the built-in AI
#   tetris         Tetris — Neon Edition
#   snake          Snake — Neon Garden Edition
DIRS = tailwindDemo widgetGallery widgetLab markdownDemo ewuiKitDemo gomoku tetris snake

all: $(DIRS)

$(DIRS):
	@$(MAKE) -C $@

.PHONY: all clean $(DIRS)

clean:
	@for dir in $(DIRS); do \
		$(MAKE) -C $$dir clean; \
	done
