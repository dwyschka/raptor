# rpd_dispatch.c is shared, not copied: it is the one place that knows
# libbase's dispatch wire format, and a second copy of it here would be a
# second thing to keep in step with the firmware.
VPATH := ../rpd

SRCS := rptz.c rptz_cmd.c rptz_http.c rpd_dispatch.c
OBJS := $(SRCS:.c=.o)
BIN  := rptz

all: $(BIN)

$(BIN): $(OBJS)
	@echo "  LD      $@"
	$(Q)$(CC) -o $@ $^ $(LIBS) $(LDFLAGS)

%.o: %.c
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS) -I../rpd -MMD -MP -c $< -o $@

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(BIN)

-include $(OBJS:.o=.d)

.PHONY: all clean
