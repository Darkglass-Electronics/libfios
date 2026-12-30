// SPDX-FileCopyrightText: 2024-2026 Filipe Coelho <falktx@darkglass.com>
// SPDX-License-Identifier: ISC

#include "libfios-serial.h"
#include "libfios-stream.h"
#include "utils.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/semaphore.h>
#include <pthread.h>
#elif defined(_WIN32)
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#include <semaphore.h>
#endif

#define DEBUG_PRINT(...)
// #define DEBUG_PRINT(...) printf(__VA_ARGS__)

typedef struct _fios_file_t {
    fios_serial_t* serial;
    libfios_stream_functions funcs;
    void* cookie;
    const char* error;
   #if defined(__APPLE__)
    mach_port_t task;
    semaphore_t sem;
    pthread_t thread;
   #elif defined(_WIN32)
    HANDLE sem;
    HANDLE thread;
   #else
    sem_t sem;
    pthread_t thread;
   #endif
    long current, size;
    unsigned int buffer_size;
    fios_file_status_t status;
} fios_file_t;

#ifdef _WIN32
static unsigned __stdcall _fios_thread_close()
#else
static void* _fios_thread_close()
#endif
{
   #ifdef _WIN32
    _endthreadex(0);
    return 0;
   #else
    return NULL;
   #endif
}

#ifdef _WIN32
static unsigned __stdcall _fios_thread_error(fios_file_t* const f)
#else
static void* _fios_thread_error(fios_file_t* const f)
#endif
{
    f->error = "serial port operation failed";
    f->status = fios_file_status_error;
    fprintf(stderr, "serial port operation failed!\n");
    return _fios_thread_close();
}

#ifdef _WIN32
static unsigned __stdcall _fios_receive_thread(void* const arg)
#else
static void* _fios_receive_thread(void* const arg)
#endif
{
    fios_file_t* const f = (fios_file_t*)arg;
    fios_serial_t* const s = f->serial;

    char buf[MAX_PAYLOAD_SIZE_RECV];
    char cmd[CMD_SIZE];
    bool test;

   #if defined(__APPLE__)
    semaphore_signal(f->sem);
   #elif defined(_WIN32)
    ReleaseSemaphore(f->sem, 1, NULL);
   #else
    sem_post(&f->sem);
   #endif

    DEBUG_PRINT("waiting for size\n");

    if (! fios_serial_read_cmd(s, cmd))
    {
        if (f->cookie == NULL)
        {
            fprintf(stderr, "output file was closed while opening serial port!\n");
            return _fios_thread_close();
        }

        fprintf(stderr, "size read failed, forcing reopen of serial port now!\n");

        char* const devpath = s->devpath;
        s->devpath = NULL;
        fios_serial_close(s);
        f->serial = fios_serial_open(devpath);
        free(devpath);

        if (f->serial == NULL)
        {
            f->error = "serial port reopen failed";
            f->status = fios_file_status_error;
            fprintf(stderr, "serial port reopen failed!\n");
            return _fios_thread_close();
        }

        if (! fios_serial_read_cmd(s, cmd))
        {
            if (f->cookie == NULL)
            {
                fprintf(stderr, "output file was closed while reopening serial port!\n");
                return _fios_thread_close();
            }

            f->error = "serial port reopen read failed";
            f->status = fios_file_status_error;
            fprintf(stderr, "serial port reopen read failed!\n");
            return _fios_thread_close();
        }
    }

    if (cmd[0] != 's' || cmd[1] != ' ')
    {
        f->error = "unexpected data received (invalid first command)";
        f->status = fios_file_status_error;
        fprintf(stderr, "error invalid command type %02x:'%c' %02x:'%c'\n", cmd[0], cmd[0], cmd[1], cmd[1]);
        return _fios_thread_close();
    }

    cmd[CMD_SIZE - 1] = 0;

    // size comes as 2nd arg
    const long int size = strtol(cmd + 2, NULL, 16);

    if (cmd[0] != 's' || cmd[1] != ' ')
    {
        f->error = "unexpected data received (invalid size)";
        f->status = fios_file_status_error;
        fprintf(stderr, "invalid file size %ld\n", size);
        return _fios_thread_close();
    }

    DEBUG_PRINT("file size %ld\n", size);

    f->size = size;

    bool quitReceived = false;
    while (f->cookie != NULL && f->status != fios_file_status_error && f->current != size)
    {
        DEBUG_PRINT("waiting for command\n");

        test = fios_serial_read_cmd(s, cmd);
        assert_return(test, _fios_thread_error(f));

        if (cmd[0] == 'q' && (cmd[1] == 0 || cmd[1] == ' '))
        {
            quitReceived = true;
            break;
        }

        if (cmd[0] != 'w' || cmd[1] != ' ')
        {
            f->error = "unexpected data received (invalid command)";
            f->status = fios_file_status_error;
            fprintf(stderr, "error invalid command type %02x:'%c' %02x:'%c'\n", cmd[0], cmd[0], cmd[1], cmd[1]);
            break;
        }

        cmd[CMD_SIZE - 1] = 0;

        // size comes as 2nd arg
        long int size = strtol(cmd + 2, NULL, 16);

        DEBUG_PRINT("waiting for payload of size %ld | 0x%08lx\n", size, size);
        test = fios_serial_read_payload(s, buf, size);
        assert_return(test, _fios_thread_error(f));

        DEBUG_PRINT("payload received, sending ok back\n");
        test = fios_serial_write_cmd(s, "ok");
        assert_return(test, _fios_thread_error(f));

        // write received buffer to file
        for (unsigned int w = 0, total = 0; total < size; total += w)
        {
            w = f->funcs.write(buf + total, 1, size - total, f->cookie);

            if (w == 0)
            {
                f->error = "failed to write to output file";
                f->status = fios_file_status_error;
                perror("error partial write");
                break;
            }
        }

        f->current += size;
    }

    if (f->cookie != NULL && f->status != fios_file_status_error && f->current == size)
    {
        f->status = fios_file_status_completed;

        if (! quitReceived)
        {
            test = fios_serial_read_cmd(s, cmd);
            assert_return(test, _fios_thread_error(f));

            if (cmd[0] != 'q' || (cmd[1] != 0 && cmd[1] != ' '))
            {
                f->error = "unexpected data received (invalid quit command)";
                f->status = fios_file_status_error;
                fprintf(stderr, "error invalid quit command %02x:'%c' %02x:'%c'\n", cmd[0], cmd[0], cmd[1], cmd[1]);
            }
        }
    }

    DEBUG_PRINT("_fios_receive_thread done\n");
    return _fios_thread_close();
}

#ifdef _WIN32
static unsigned __stdcall _fios_send_thread(void* const arg)
#else
static void* _fios_send_thread(void* const arg)
#endif
{
    fios_file_t* const f = (fios_file_t*)arg;
    fios_serial_t* const s = f->serial;

    char buf[MAX_PAYLOAD_SIZE_SEND];
    char cmd[CMD_SIZE];
    bool test;

   #if defined(__APPLE__)
    semaphore_signal(f->sem);
   #elif defined(_WIN32)
    ReleaseSemaphore(f->sem, 1, NULL);
   #else
    sem_post(&f->sem);
   #endif

    DEBUG_PRINT("writing size for %ld | 0x%lx bytes\n", f->size, f->size);

    // encode size command as first byte, followed by size
    snprintf(cmd, CMD_SIZE, "s 0x%08lx", f->size);

    test = fios_serial_write_cmd(s, cmd);
    assert_return(test, _fios_thread_error(f));

    while (f->cookie != NULL)
    {
        const unsigned int r = f->funcs.read(buf, 1, f->buffer_size, f->cookie);

        DEBUG_PRINT("main file read return %d | 0x%x bytes\n", r, r);

        if (r == 0)
            break;

        DEBUG_PRINT("writing command for %d | 0x%x bytes\n", r, r);

        // encode write command as first byte, followed by expected size, and then the payload
        snprintf(cmd, CMD_SIZE, "w 0x%08x", r);

        test = fios_serial_write_cmd(s, cmd);
        assert_return(test, _fios_thread_error(f));

        DEBUG_PRINT("writing payload for %d | 0x%x bytes\n", r, r);
        test = fios_serial_write_payload(s, buf, r);
        assert_return(test, _fios_thread_error(f));

        DEBUG_PRINT("waiting for ok signal for %d | 0x%x bytes\n", r, r);
        test = fios_serial_read_cmd(s, cmd);

        if (! test)
            return _fios_thread_error(f);

        f->current += r;
    }

    f->status = fios_file_status_completed;

    DEBUG_PRINT("writing command for close\n");
    test = fios_serial_write_cmd(s, "q");
    assert_return(test, _fios_thread_error(f));

    DEBUG_PRINT("_fios_send_thread done\n");
    return _fios_thread_close();
}

static bool _fios_thread_sem_wait(fios_file_t* const f)
{
    void* const cookie = f->cookie;

   #if defined(__APPLE__)
    struct mach_timespec timeout = { 0 };
    timeout.tv_sec = 1;

    if (semaphore_timedwait(f->sem, timeout) == KERN_SUCCESS)
        return true;
   #elif defined(_WIN32)
    if (WaitForSingleObject(f->sem, 1000) == WAIT_OBJECT_0)
        return true;
   #else
    struct timespec timeout;
    clock_gettime(CLOCK_REALTIME, &timeout);
    ++timeout.tv_sec;

    if (sem_timedwait(&f->sem, &timeout) == 0)
        return true;
   #endif

    f->error = "serial port thread failed to start";
    f->status = fios_file_status_error;
    f->cookie = NULL;
    f->funcs.close(cookie);
    return false;
}

fios_file_t* fios_file_receive(fios_serial_t* const s, const char* const outpath)
{
    fios_file_t* const f = (fios_file_t*)calloc(1, sizeof(fios_file_t));

    if (f == NULL)
    {
        fprintf(stderr, "fios: out of memory\n");
        return NULL;
    }

    FILE* file;
   #ifdef _WIN32
    WCHAR loutpath[MAX_PATH];
    if (MultiByteToWideChar(CP_UTF8, 0, outpath, -1, loutpath, MAX_PATH) != 0)
        file = _wfopen(loutpath, L"wb");
    else
        file = NULL;
   #else
    file = fopen(outpath, "wb");
   #endif

    if (file == NULL)
    {
        fprintf(stderr, "fios: failed to open file '%s' for writing, error %d: %s\n", outpath, errno, strerror(errno));
        goto error_free;
    }

    fseek(file, 0, SEEK_SET);

    f->serial = s;
    f->cookie = file;
    f->funcs.read = NULL;
    f->funcs.write = (libfios_stream_write*)fwrite;
    f->funcs.close = (libfios_stream_close*)fclose;
    f->error = NULL;
    f->current = f->size = 0;
    f->buffer_size = MAX_PAYLOAD_SIZE_RECV;
    f->status = fios_file_status_in_progress;

   #if defined(__APPLE__)
    f->task = mach_task_self();
    semaphore_create(f->task, &f->sem, SYNC_POLICY_FIFO, 0);
   #elif defined(_WIN32)
    f->sem = CreateSemaphoreA(NULL, 0, 1, NULL);
   #else
    sem_init(&f->sem, 0, 0);
   #endif

   #ifdef _WIN32
    f->thread = (HANDLE)_beginthreadex(NULL, 0, _fios_receive_thread, f, 0, NULL);
    if (f->thread == NULL)
    {
        fprintf(stderr, "fios: failed to create sender thread, error %d: %s\n",
                GetLastError(), GetLastErrorString(GetLastError()));
        goto error_close;
    }

   #else
    if (pthread_create(&f->thread, NULL, _fios_receive_thread, f) != 0)
    {
        fprintf(stderr, "fios: failed to create sender thread, error %d: %s\n", errno, strerror(errno));
        goto error_close;
    }
   #endif

    if (! _fios_thread_sem_wait(f))
        goto error_free;

    return f;

error_close:
    fclose(file);

error_free:
    free(f);
    return NULL;
}

fios_file_t* fios_file_send(fios_serial_t* const s, const char* const inpath, unsigned int buffer_size)
{
    FILE* file;
   #ifdef _WIN32
    WCHAR linpath[MAX_PATH];
    if (MultiByteToWideChar(CP_UTF8, 0, inpath, -1, linpath, MAX_PATH) != 0)
        file = _wfopen(linpath, L"rb");
    else
        file = NULL;
   #else
    file = fopen(inpath, "rb");
   #endif

    if (file == NULL)
    {
        fprintf(stderr, "fios: failed to open file '%s' for reading, error %d: %s\n", inpath, errno, strerror(errno));
        return NULL;
    }

    fseek(file, 0, SEEK_END);
    const long size = ftell(file);

    if (size > MAX_FILE_SIZE)
    {
        fprintf(stderr, "fios: file is too big! must be < 2GiB\n");
        goto error_close;
    }

    fseek(file, 0, SEEK_SET);

    {
        const libfios_stream_functions funcs = {
            .read = (libfios_stream_read*)fread,
            .write = NULL,
            .close = (libfios_stream_close*)fclose,
        };
        return fios_file_send_stream(s, size, buffer_size, funcs, file);
    }

error_close:
    fclose(file);
    return NULL;
}

fios_file_t* fios_file_send_stream(fios_serial_t* const s,
                                   const long size,
                                   const unsigned int buffer_size,
                                   const libfios_stream_functions funcs,
                                   void* const cookie)
{
    fios_file_t* const f = (fios_file_t*)calloc(1, sizeof(fios_file_t));

    if (f == NULL)
    {
        fprintf(stderr, "fios: out of memory\n");
        return NULL;
    }

    f->serial = s;
    f->funcs = funcs;
    f->cookie = cookie;
    f->error = NULL;
    f->current = 0;
    f->size = size > 0 ? size : 0;
    f->buffer_size = buffer_size > 0 && buffer_size < MAX_PAYLOAD_SIZE_RECV
                   ? buffer_size
                   : MAX_PAYLOAD_SIZE_SEND;
    f->status = fios_file_status_in_progress;

   #if defined(__APPLE__)
    f->task = mach_task_self();
    semaphore_create(f->task, &f->sem, SYNC_POLICY_FIFO, 0);
   #elif defined(_WIN32)
    f->sem = CreateSemaphoreA(NULL, 0, 1, NULL);
   #else
    sem_init(&f->sem, 0, 0);
   #endif

   #ifdef _WIN32
    f->thread = (HANDLE)_beginthreadex(NULL, 0, _fios_send_thread, f, 0, NULL);
    if (f->thread == NULL)
    {
        fprintf(stderr, "fios: failed to create sender thread, error %d: %s\n",
                GetLastError(), GetLastErrorString(GetLastError()));
        goto error_close;
    }
   #else
    if (pthread_create(&f->thread, NULL, _fios_send_thread, f) != 0)
    {
        fprintf(stderr, "fios: failed to create sender thread, error %d: %s\n", errno, strerror(errno));
        goto error_close;
    }
   #endif

    if (! _fios_thread_sem_wait(f))
        goto error_free;

    return f;

error_close:
    funcs.close(cookie);

error_free:
    free(f);
    return NULL;
}

fios_file_status_t fios_file_idle(const fios_file_t* const f, float* const progress)
{
    assert_return(f != NULL, fios_file_status_error);

    if (progress != NULL)
        *progress = f->size != 0 ? (double)f->current / f->size : 0.f;

    return f->status;
}

float fios_file_get_progress(const fios_file_t* const f)
{
    assert_return(f != NULL, 0.f);

    return f->size != 0 ? (double)f->current / f->size : 0.f;
}

unsigned int fios_file_get_size(const fios_file_t* const f)
{
    return f->size;
}

void fios_file_close(fios_file_t* const f)
{
    assert_return(f != NULL,);

    void* const cookie = f->cookie;

    if (cookie != NULL)
    {
        f->cookie = NULL;
        f->funcs.close(cookie);
    }

    fios_serial_cancel(f->serial);

   #if defined(__APPLE__)
    pthread_join(f->thread, NULL);
    semaphore_destroy(f->task, f->sem);
   #elif defined(_WIN32)
    WaitForSingleObject(f->thread, INFINITE);
    CloseHandle(f->thread);
    CloseHandle(f->sem);
   #else
    pthread_join(f->thread, NULL);
    sem_destroy(&f->sem);
   #endif

    free(f);
}

const char* fios_file_get_last_error(fios_file_t* const f)
{
    assert_return(f != NULL, "null pointer");

    return f->error != NULL ? f->error : "no error";
}
