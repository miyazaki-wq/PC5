/* SPDX-License-Identifier: GPL-3.0-or-later */
/* PC5: a game's tile on the PS5's home screen (pc5_home.h). */
#include "pc5_home.h"
#include "pc5_i18n.h"
#include "pc5_image.h"
#include "pc5_tile.h"
#include "third_party/psfwd/psfwd.h"

#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TILE_TINT 0xff2a3442u   /* the screens' own background, for a game without a cover */

/* 1 when dir is id's tile: an app of its own for it (pc5-tile.json, pc5_tile.h), or a
 * forwarder that starts PC5 with id (its "--rom" argument). */
static int tile_of(const char *dir, const char *id, psfwd_info *info)
{
    char game[PC5_ID], error[PC5_ERROR];
    if (pc5_tile_read(dir, game, error, sizeof(error)) == 1) return !strcmp(game, id);
    if (!psfwd_read(dir, info) || strcmp(info->target, PC5_TITLE_ID)) return 0;
    for (int i = 0; i + 1 < info->argc; i++)
        if (!strcmp(info->argv[i], "--rom") && !strcmp(info->argv[i + 1], id)) return 1;
    return 0;
}

int pc5_home_find(const char *root, const char *id, char out[PC5_HOME_ID])
{
    DIR *folder;
    struct dirent *entry;
    psfwd_info *info;
    int found = 0;

    out[0] = 0;
    if (!root || !id || !id[0] || !(folder = opendir(root))) return 0;
    if (!(info = pc5_alloc(sizeof(*info)))) {
        closedir(folder);
        return 0;
    }
    while (!found && (entry = readdir(folder))) {
        char dir[PC5_PATH];
        if (!psfwd_valid_title_id(entry->d_name) || pc5_join(dir, sizeof(dir), root, entry->d_name) ||
            !pc5_is_dir(dir))
            continue;
        if (tile_of(dir, id, info)) {
            pc5_copy(out, PC5_HOME_ID, entry->d_name);
            found = 1;
        }
    }
    closedir(folder);
    pc5_free(info);
    return found;
}

/* A registered tile's copies on the console (appmeta/ and app/ under user, made by
 * ShadowMountPlus when it registered the tile, and kept up to date by pc5_tile_art):
 * with only the tile's folder deleted the tile stays on the home screen, so its
 * copies go too. Best effort, as the refresh that writes them. */
static void remove_copies(const char *user, const char *title_id)
{
    char copy[PC5_PATH];

    if (!user || !user[0] || !title_id) return;
    for (int i = 0; i < 2; i++) {
        Pc5Remove remove = { 0 };

        if (pc5_format(copy, sizeof(copy), "%s/%s/%s", user, i ? "app" : "appmeta", title_id) ||
            !pc5_is_dir(copy) || pc5_tree_delete_begin(&remove, copy))
            continue;
        while (pc5_remove_step(&remove, 50)) {}
        pc5_remove_end(&remove);
    }
}

/* Unregisters a tile through the remover payload in app (pc5remover.elf, beside
 * pc5child.elf): PC5 writes the request, elfldr runs the payload outside PC5, and
 * the console's own uninstall takes the registration (app.db and the copies under
 * user) away. 0 when the console accepted, -1 otherwise; best effort, the tile's
 * folder still goes. The request dir is the payload's own (pc5remover.c). */
static int home_unregister(const char *app, const char *title_id)
{
    static const char *const room = "/data/prospero-win/title-remover";
    char given[PC5_PATH], path[PC5_PATH], nonce[32], answer[256], request[128];
    Pc5Buf elf = { 0 }, text = { 0 };
    int status = -1, fd, len;

    if (!app || !app[0] || !title_id) return -1;
    if (pc5_mkdirs(room)) return -1;
    snprintf(nonce, sizeof(nonce), "%08x%08x", (unsigned)time(NULL), (unsigned)getpid());
    len = snprintf(request, sizeof(request), "title=%s\nnonce=%s\n", title_id, nonce);
    if (len < 0 || (size_t)len >= sizeof(request)) return -1;
    if (pc5_format(given, sizeof(given), "%s/request.tmp", room) || pc5_write_file(given, request, (size_t)len)) return -1;
    if (pc5_format(path, sizeof(path), "%s/request", room) || rename(given, path)) return -1;
    if (pc5_format(path, sizeof(path), "%s/pc5remover.elf", app) || pc5_read_file(path, &elf, 1u << 20) ||
        elf.len < 4 || memcmp(elf.data, "\177ELF", 4))
        goto done;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) goto done;
    {
        struct timeval timeout = { 10, 0 };
        struct sockaddr_in address = { 0 };

        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        address.sin_family = AF_INET;
        address.sin_port = htons(9021);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(fd, (struct sockaddr *)&address, sizeof(address))) { close(fd); goto done; }
    }
    {
        size_t sent = 0;

        while (sent < elf.len) {
            ssize_t count = send(fd, elf.data + sent, elf.len - sent, 0);

            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { close(fd); goto done; }
            sent += (size_t)count;
        }
    }
    close(fd);
    if (pc5_format(path, sizeof(path), "%s/result", room)) goto done;
    for (int i = 0; i < 60 && status; i++) {
        size_t used;

        pc5_buf_free(&text);
        if (pc5_read_file(path, &text, sizeof(answer) - 1)) { usleep(250000); continue; }
        used = text.len < sizeof(answer) - 1 ? text.len : sizeof(answer) - 1;
        memcpy(answer, text.data, used);
        answer[used] = 0;
        if (strstr(answer, nonce) && strstr(answer, "code=00000000")) status = 0;
        else usleep(250000);
    }
done:
    pc5_buf_free(&elf);
    pc5_buf_free(&text);
    return status;
}

int pc5_home_remove(const char *root, const char *id, const char *user, const char *app)
{
    char title_id[PC5_HOME_ID];
    int removed = 0;

    /* A game has one tile; more, made by hand or by another tool, go too. The console
     * unregisters it first (what the home screen shows is the registration, not the
     * folder), then its folder goes, then any copies left under user. */
    while (removed < 64 && pc5_home_find(root, id, title_id)) {
        (void)home_unregister(app, title_id);
        if (!psfwd_remove(root, title_id)) return -1;
        remove_copies(user, title_id);
        removed++;
    }
    return removed;
}

/* A centred square copied out of img (the middle of it), or -1. */
static int centre_square(const Pc5Image *img, Pc5Image *out)
{
    int side = img->w < img->h ? img->w : img->h;
    int left = (img->w - side) / 2, top = (img->h - side) / 2;

    *out = (Pc5Image){ 0 };
    if (pc5_image_new(out, side, side)) return -1;
    for (int y = 0; y < side; y++)
        memcpy(out->px + (size_t)y * side, img->px + (size_t)(top + y) * img->w + left, (size_t)side * 4);
    return 0;
}

int pc5_home_icon(const Pc5Image *cover, uint32_t tint, Pc5Image *icon)
{
    const int side = PC5_HOME_ICON;
    Pc5Image square = { 0 };

    *icon = (Pc5Image){ 0 };
    if (!cover || !cover->px || cover->w <= 0 || cover->h <= 0) {
        if (pc5_image_new(icon, side, side)) return -1;
        for (int i = 0; i < side * side; i++) icon->px[i] = 0xff000000u | tint;
        return 0;
    }
    /* The cover's centred square, full-bleed: the tile is filled edge to edge.
     * A portrait cover loses its top and bottom, never stretched. */
    if (centre_square(cover, &square)) return -1;
    if (pc5_image_resize(&square, side, side, icon)) {
        pc5_image_free(&square);
        return -1;
    }
    pc5_image_free(&square);
    for (int i = 0; i < side * side; i++) icon->px[i] |= 0xff000000u;
    return 0;
}

int pc5_home_picture(const char *library_root, const char *prefix, Pc5Buf *png)
{
    char path[PC5_PATH];
    Pc5Image cover = { 0 }, icon = { 0 };
    uint32_t tint = TILE_TINT;
    int status;

    *png = (Pc5Buf){ 0 };
    /* The tile picture chosen for it (Appearance › Tile picture): its centred square. */
    if (!pc5_format(path, sizeof(path), "%s/prefixes/%s/pc5/icon.bin", library_root, prefix) &&
        !pc5_cover_load(path, &icon, NULL) && icon.w > 0 && icon.h > 0) {
        Pc5Image sized = { 0 }, square = { 0 };
        if (icon.w == PC5_HOME_ICON && icon.h == PC5_HOME_ICON) sized = icon, icon = (Pc5Image){ 0 };
        else if (!centre_square(&icon, &square)) {
            if (pc5_image_resize(&square, PC5_HOME_ICON, PC5_HOME_ICON, &sized)) sized = (Pc5Image){ 0 };
            pc5_image_free(&square);
        }
        pc5_image_free(&icon);
        if (sized.px) {
            status = pc5_image_png(&sized, png) ? -1 : 0;
            pc5_image_free(&sized);
            if (!status) return 0;
            pc5_buf_free(png);
        }
    }
    pc5_image_free(&icon);
    /* Otherwise one made from its cover. */
    if (pc5_format(path, sizeof(path), "%s/prefixes/%s/pc5/cover.bin", library_root, prefix) ||
        pc5_cover_load(path, &cover, &tint))
        cover = (Pc5Image){ 0 };
    status = pc5_home_icon(cover.px ? &cover : NULL, tint & 0xffffffu, &icon) || pc5_image_png(&icon, png) ? -1 : 0;
    if (status) pc5_buf_free(png);
    pc5_image_free(&cover);
    pc5_image_free(&icon);
    return status;
}

int pc5_home_add(const char *root, const char *template_dir, const char *library_root, const char *id,
                 const char *prefix, const char *name, char out[PC5_HOME_ID], char *error, size_t size)
{
    char path[PC5_PATH];
    Pc5Buf png = { 0 };
    int status = -1;

    out[0] = 0;
    if (pc5_format(path, sizeof(path), "%s/eboot.bin", template_dir) || !pc5_is_file(path) ||
        pc5_format(path, sizeof(path), "%s/sce_module/libc.prx", template_dir) || !pc5_is_file(path)) {
        pc5_format(error, size, N_("The tile's program is missing from PC5's app (pc5/forwarder)."));
        return -1;
    }
    if (!pc5_home_find(root, id, out) && (pc5_mkdirs(root) || !psfwd_new_title_id(root, out))) {
        pc5_format(error, size, N_("PC5 can't use %s: %s."), root, strerror(errno));
        return -1;
    }
    if (pc5_home_picture(library_root, prefix, &png)) {
        pc5_format(error, size, N_("PC5 ran out of memory making the tile's picture."));
        goto done;
    }
    {
        const char *const argv[] = { "--rom", id, "--exit-after-game" };
        psfwd_spec spec = { 0 };
        char reason[200] = "";
        spec.title_id = out;
        spec.name = name && name[0] ? name : id;
        spec.target = PC5_TITLE_ID;
        spec.argc = 3;
        spec.argv = argv;
        spec.creator = "PC5 " PC5_VERSION;
        spec.icon0_png = (psfwd_blob){ png.data, png.len };
        if (!psfwd_write(root, template_dir, &spec, reason, sizeof(reason))) {
            pc5_format(error, size, N_("PC5 can't write the tile in %s: %s."), root, reason);
            goto done;
        }
    }
    status = 0;
done:
    if (status) out[0] = 0;
    pc5_buf_free(&png);
    return status;
}
