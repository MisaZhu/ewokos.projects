DIRS := llm llm_server

all: $(DIRS)

$(DIRS):
	@$(MAKE) -C $@

# Both binaries recurse into llm_libs (libllm.a rm+ar); serialize so -j
# cannot race two sub-makes on the same archive.
llm_server: llm

.PHONY: all clean $(DIRS)

clean:
	@for dir in $(DIRS); do \
		$(MAKE) -C $$dir clean; \
	done