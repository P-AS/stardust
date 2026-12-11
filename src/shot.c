// Takes a screenshot of a movie: plays it from power-on, with the game drawing as usual, and saves
// the picture of one frame as a PNG file. Use it to look at a search's result without opening it in
// Chimera.
//
//   shot <work> <movie.bin> <frame> <out.png> [scale]
//
// 1. Play the movie up to <frame>: that many frames, so the picture is the one Chimera shows on
// that
//    frame. Past the movie's end, no buttons are pressed.
// 2. Ask the core for the picture, in the size set in the work folder's settings (the Chimera
//    project's resolution).
// 3. Write it as a PNG, each pixel `scale` times wider and taller (1 when left out).
//
// It takes about as long as playing the movie with pictures: some 15 seconds for 3,000 frames.
#include <png.h>
#include "engine.h"

extern int chimera_video_width(void), chimera_video_height(void);
extern void chimera_video_bgra(uint32_t *out); // one 32-bit pixel each: blue, green, red, unused

// libpng writes through this, so that the file is written with write(): the core replaces fwrite()
// for writing, and nothing would reach the disk.
static void write_to_file(png_structp png, png_bytep data, png_size_t length) {
    int file = *(int *)png_get_io_ptr(png);
    while (length > 0) {
        ssize_t written = write(file, data, length);
        if (written <= 0) png_error(png, "write failed");
        data += written, length -= written;
    }
}
static void flush_nothing(png_structp png) {
    (void)png;
}

// Writes the picture (BGRA pixels, `width` x `height`) to `path` as an RGB PNG, each pixel `scale`
// times bigger. Returns 1 if it worked.
static int save_png(const char *path, const uint32_t *pixels, int width, int height, int scale) {
    int file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file < 0) {
        perror(path);
        return 0;
    }
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    unsigned char *row = malloc(3 * width * scale);
    if (!info || !row || setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        close(file);
        return 0;
    }
    png_set_write_fn(png, &file, write_to_file, flush_nothing);
    png_set_IHDR(png, info, width * scale, height * scale, 8, PNG_COLOR_TYPE_RGB,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width * scale; x++) {
            uint32_t pixel = pixels[y * width + x / scale];
            row[3 * x] = pixel >> 16 & 255; // red
            row[3 * x + 1] = pixel >> 8 & 255;
            row[3 * x + 2] = pixel & 255; // blue
        }
        for (int copy = 0; copy < scale; copy++)
            png_write_row(png, row);
    }
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    free(row);
    return !close(file);
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: shot <work> <movie.bin> <frame> <out.png> [scale]\n");
        return 1;
    }
    int n, last = atoi(argv[3]), scale = argc > 5 ? atoi(argv[5]) : 1;
    if (scale < 1 || scale > 8) scale = 1;
    input_t *movie = load_movie(argv[2], &n);
    // the game changes to the work folder, so the file's full name is needed first
    char path[4096];
    if (argv[4][0] == '/')
        snprintf(path, sizeof path, "%s", argv[4]);
    else if (!getcwd(path, sizeof path - strlen(argv[4]) - 2))
        return 1;
    else
        strcat(strcat(path, "/"), argv[4]);
    start_game(argv[1]);
    for (int frame = 0; frame < last; frame++)
        play_frame(frame < n ? movie[frame] : (input_t){0});
    int width = chimera_video_width(), height = chimera_video_height();
    uint32_t *pixels = malloc(sizeof *pixels * width * height);
    chimera_video_bgra(pixels);
    int ok = save_png(path, pixels, width, height, scale);
    dprintf(1, ok ? "saved %s: frame %d, %dx%d\n" : "NOT SAVED: %s\n", path, last, width * scale,
            height * scale);
    _exit(!ok);
}
