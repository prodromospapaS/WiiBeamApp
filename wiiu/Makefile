# Build with ./build.sh, which runs this inside the devkitPro container.
TARGET    := wiibeam
BUILD     := build
DEVKITPRO ?= /opt/devkitpro
include $(DEVKITPRO)/wut/share/wut_rules

ROOTS := $(DEVKITPRO)/wut $(DEVKITPRO)/wut/usr $(DEVKITPRO)/portlibs/wiiu $(DEVKITPRO)/portlibs/ppc
OBJ   := $(patsubst source/%.cpp,$(BUILD)/%.o,$(wildcard source/*.cpp)) \
         $(patsubst source/quirc/%.c,$(BUILD)/quirc_%.o,$(wildcard source/quirc/*.c))
CFLAGS   := -O2 -ffunction-sections $(MACHDEP) -D__WIIU__ -D__WUT__ -Isource/quirc
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -ffunction-sections $(MACHDEP) \
            -D__WIIU__ -D__WUT__ $(ROOTS:%=-I%/include) -I$(DEVKITPRO)/portlibs/wiiu/include/SDL2 -Isource/quirc
LDFLAGS  := $(ARCH) $(RPXSPECS) -Wl,--gc-sections
LIBS     := $(ROOTS:%=-L%/lib) -lmocha -lSDL2_ttf -lharfbuzz -lfreetype -lbz2 -lSDL2_image -lpng -ljpeg -lwebp -lSDL2 -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lbrotlidec -lbrotlicommon -lz -lwut

.DEFAULT_GOAL := $(BUILD)/$(TARGET).wuhb

$(BUILD)/$(TARGET).wuhb: $(BUILD)/$(TARGET).rpx $(wildcard content/*) $(wildcard meta/*)
	wuhbtool $< $@ --content=content --name="WiiBeam" --short-name="WiiBeam" --author="WiiBeam" \
	  --icon=meta/icon.png --tv-image=meta/tv.png --drc-image=meta/drc.png

$(BUILD)/$(TARGET).rpx: $(BUILD)/$(TARGET).elf
	elf2rpl $< $@

$(BUILD)/$(TARGET).elf: $(OBJ)
	$(CXX) $(LDFLAGS) $^ $(LIBS) -o $@

$(BUILD)/%.o: source/%.cpp $(wildcard source/*.h)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/quirc_%.o: source/quirc/%.c $(wildcard source/quirc/*.h)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@
