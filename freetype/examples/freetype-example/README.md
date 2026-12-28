# FreeType Example

This is a simple example of initializing FreeType library, loading a font from a filesystem, and rendering a line of text.

The example loads a bundled subset of DejaVu Sans from a LittleFS filesystem image (flashed to the board together with the application) and renders "FreeType" text into the console as ASCII art.

This example doesn't require any special hardware and can run on any development board.

## Font asset

`main/assets/DejaVuSans-FreeType.ttf` is a 4.6 KiB subset generated from [DejaVu Sans](https://github.com/espressif/esp-docs/raw/f036a337d8bee5d1a93b2264ecd29255baec4260/src/esp_docs/fonts/DejaVuSans.ttf) (Version 2.33) containing only the glyphs used in `"FreeType"`, generated with:

```bash
pyftsubset DejaVuSans.ttf --text="FreeType" \
    --output-file=DejaVuSans-FreeType.ttf
```

The source font is distributed under the Bitstream Vera and Arev Fonts licenses (with DejaVu changes in the public domain); a copy of the license notice is included at `main/assets/LICENSE-DejaVu.txt`.

## Building and running

Run the application as usual for an ESP-IDF project. For example, for ESP32:
```
idf.py set-target esp32
idf.py -p PORT flash monitor
```

## Example output

The example should output the following:

```
I (468) main_task: Calling app_main()
I (538) example: FreeType library initialized
I (1258) example: Font loaded
I (1268) example: Rendering char: 'F'
I (1388) example: Rendering char: 'r'
I (1528) example: Rendering char: 'e'
I (1658) example: Rendering char: 'e'
I (1798) example: Rendering char: 'T'
I (1938) example: Rendering char: 'y'
I (2078) example: Rendering char: 'p'
I (2208) example: Rendering char: 'e'


######.                          #########
##                                  +#
##      #####   +###+    +###+      +#   +#    ########     +###+
##      ##+    +#. .#+  +#. .#+     +#    #+   #+##+ .#+   +#. .#+
######  ##     #+   +#  #+   +#     +#    ##  +# ##   +#   #+   +#
##      ##    .####### .#######     +#    .#  ## ##   .#  .#######
##      ##    .#.      .#.          +#     #+.#. ##   .#  .#.
##      ##     #+       #+          +#     +###  ##   +#   #+
##      ##     ##+  ++  ##+  ++     +#      ##+  ##+ .#+   ##+  ++
##      ##      +####    +####      +#      ##   ######     +####
                                            ##   ##
                                           +#.   ##
                                          ##+    ##
```
