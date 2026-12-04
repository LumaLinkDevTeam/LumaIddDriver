/* SPDX-License-Identifier: MS-PL
 * Copyright (c) 2026 LumaLinkDevTeam
 *
 * frame-capture: a minimal LumaIddDriver frame consumer written against the
 * C interface of lumaidd.dll. It connects to a virtual display, prints the
 * frame rate once per second and can save one frame as a BMP file.
 *
 * Create the display first, for example from an elevated prompt:
 *   lumaidd-device create --width 1920 --height 1080
 * then, from a normal prompt:
 *   frame-capture --seconds 10 --save frame.bmp
 */
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "lumaidd/lumaidd.h"

static void usage(void)
{
    fwprintf(stderr,
        L"Usage: frame-capture [--name NAME | --instance-id ID] [--seconds N] [--save FILE.bmp]\n"
        L"  --name NAME        instance name of the virtual display (default VirtualDisplay)\n"
        L"  --instance-id ID   full device instance ID instead of --name\n"
        L"  --seconds N        run time, default 5\n"
        L"  --save FILE.bmp    save the first received frame\n");
}

static void report(const char* what, lumaidd_status status, const lumaidd_error* error)
{
    fprintf(stderr, "%s failed: %s (status %d, Win32 %lu, resource fault %d, detail 0x%08lX)\n", what,
        lumaidd_status_string(status), (int)status, (unsigned long)error->win32, (int)error->resource_fault,
        (unsigned long)error->resource_detail);
}

/* Writes a top-down 32-bit BMP. The pixels are BGRA, which is BMP's layout. */
static int save_bmp(const wchar_t* path, const lumaidd_frame* frame)
{
    const uint32_t row = frame->width * 4;
    BITMAPFILEHEADER file;
    BITMAPINFOHEADER info;
    FILE* out = NULL;
    uint32_t y;
    memset(&file, 0, sizeof(file));
    memset(&info, 0, sizeof(info));
    file.bfType = 0x4d42; /* "BM" */
    file.bfOffBits = sizeof(file) + sizeof(info);
    file.bfSize = file.bfOffBits + row * frame->height;
    info.biSize = sizeof(info);
    info.biWidth = (LONG)frame->width;
    info.biHeight = -(LONG)frame->height; /* Negative: top-down rows. */
    info.biPlanes = 1;
    info.biBitCount = 32;
    info.biCompression = BI_RGB;
    if (_wfopen_s(&out, path, L"wb") != 0 || !out) return 0;
    fwrite(&file, sizeof(file), 1, out);
    fwrite(&info, sizeof(info), 1, out);
    for (y = 0; y < frame->height; ++y) fwrite(frame->pixels + (size_t)y * frame->stride, row, 1, out);
    fclose(out);
    return 1;
}

int wmain(int argc, wchar_t** argv)
{
    const wchar_t* name = NULL;
    const wchar_t* instance = NULL;
    const wchar_t* save = NULL;
    unsigned long seconds = 5;
    wchar_t id[256];
    size_t length = 0;
    lumaidd_client_config config;
    lumaidd_client* client = NULL;
    lumaidd_error error;
    lumaidd_status status;
    ULONGLONG start, last;
    unsigned long frames = 0, total = 0;
    int saved = 0, i;

    for (i = 1; i < argc; ++i) {
        if (i + 1 < argc && wcscmp(argv[i], L"--name") == 0) name = argv[++i];
        else if (i + 1 < argc && wcscmp(argv[i], L"--instance-id") == 0) instance = argv[++i];
        else if (i + 1 < argc && wcscmp(argv[i], L"--seconds") == 0) seconds = wcstoul(argv[++i], NULL, 10);
        else if (i + 1 < argc && wcscmp(argv[i], L"--save") == 0) save = argv[++i];
        else { usage(); return 2; }
    }
    if (!instance) {
        if (lumaidd_instance_id_from_name(name, id, sizeof(id) / sizeof(id[0]), &length) != LUMAIDD_OK) {
            usage();
            return 2;
        }
        instance = id;
    }

    memset(&config, 0, sizeof(config));
    config.struct_size = sizeof(config);
    config.frame_mode = LUMAIDD_FRAME_MODE_CPU; /* Any size, the driver's render adapter. */
    status = lumaidd_client_create(&config, &client);
    if (status != LUMAIDD_OK) {
        fprintf(stderr, "lumaidd_client_create failed: %s\n", lumaidd_status_string(status));
        return 1;
    }

    memset(&error, 0, sizeof(error));
    error.struct_size = sizeof(error);
    wprintf(L"Connecting to %ls ...\n", instance);
    status = lumaidd_client_connect(client, instance, &error);
    if (status < 0) {
        report("Connect", status, &error);
        lumaidd_client_destroy(client);
        return 1;
    }

    start = last = GetTickCount64();
    while (GetTickCount64() - start < seconds * 1000ull) {
        status = lumaidd_client_poll(client, &error);
        if (status < 0) {
            report("Poll", status, &error);
            break;
        }
        if (status == LUMAIDD_READY) {
            printf("New resource generation (reconnected).\n");
        } else if (status == LUMAIDD_FRAME) {
            lumaidd_frame frame;
            memset(&frame, 0, sizeof(frame));
            frame.struct_size = sizeof(frame);
            ++frames;
            ++total;
            if (save && !saved && lumaidd_client_get_frame(client, &frame) == LUMAIDD_OK) {
                saved = 1;
                if (save_bmp(save, &frame)) wprintf(L"Saved a %ux%u frame to %ls.\n", frame.width, frame.height, save);
                else fwprintf(stderr, L"Could not write %ls.\n", save);
            }
        } else {
            Sleep(2); /* LUMAIDD_IDLE: no new frame yet. */
        }
        if (GetTickCount64() - last >= 1000) {
            printf("%lu frames/s\n", frames);
            frames = 0;
            last = GetTickCount64();
        }
    }

    printf("Received %lu frames.\n", total);
    if (save && !saved) printf("No frame was received; is the desktop shown on the virtual display?\n");
    lumaidd_client_destroy(client);
    return status < 0 ? 1 : 0;
}
