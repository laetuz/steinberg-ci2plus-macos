#ifndef CI2PLUS_SHM_H
#define CI2PLUS_SHM_H

#include <stdint.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>

#define CI2_SHM_NAME        "/ci2plus_audio_v1"
#define CI2_SHM_MAGIC       0x43493250u /* 'CI2P' */
#define CI2_SHM_VERSION     1u

#define CI2_SAMPLE_RATE     48000u
#define CI2_CHANNELS        2u
#define CI2_RING_FRAMES     16384u
#define CI2_RING_MASK       (CI2_RING_FRAMES - 1u)

typedef struct {
    uint32_t magic;
    uint32_t version;

    _Atomic uint32_t usb_connected;     /* 1 when CI2+ USB is active */
    _Atomic uint32_t hal_io_running;    /* >0 when CoreAudio IO is running */
    _Atomic uint32_t daemon_heartbeat;  /* incremented periodically by ci2plusd */
    _Atomic uint32_t out_session_id;    /* incremented on StartIO */

    /* Playback ring: written by HAL WriteMix, read by ci2plusd USB OUT */
    _Atomic uint64_t out_write_pos;
    _Atomic uint64_t out_read_pos;
    _Atomic uint64_t out_last_write_tick;

    /* Capture ring: written by ci2plusd USB IN, read by HAL ReadInput */
    _Atomic uint64_t in_write_pos;
    _Atomic uint64_t in_read_pos;

    float out_buf[CI2_RING_FRAMES * CI2_CHANNELS];
    float in_buf[CI2_RING_FRAMES * CI2_CHANNELS];
} CI2Shm;

static inline CI2Shm *ci2_shm_open(int create_mode) {
    int fd;
    if (create_mode) {
        mode_t old_mask = umask(0);
        fd = shm_open(CI2_SHM_NAME, O_CREAT | O_RDWR, 0666);
        umask(old_mask);
    } else {
        fd = shm_open(CI2_SHM_NAME, O_RDWR, 0666);
    }
    if (fd < 0) return NULL;

    struct stat st;
    if (create_mode && fstat(fd, &st) == 0 && (size_t)st.st_size < sizeof(CI2Shm)) {
        if (ftruncate(fd, (off_t)sizeof(CI2Shm)) != 0) {
            close(fd);
            return NULL;
        }
    } else if (!create_mode) {
        if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(CI2Shm)) {
            close(fd);
            return NULL;
        }
    }

    void *ptr = mmap(NULL, sizeof(CI2Shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) return NULL;

    CI2Shm *shm = (CI2Shm *)ptr;
    if (create_mode && (shm->magic != CI2_SHM_MAGIC || shm->version != CI2_SHM_VERSION)) {
        memset(shm, 0, sizeof(CI2Shm));
        shm->version = CI2_SHM_VERSION;
        atomic_thread_fence(memory_order_release);
        shm->magic = CI2_SHM_MAGIC;
    } else if (!create_mode && (shm->magic != CI2_SHM_MAGIC || shm->version != CI2_SHM_VERSION)) {
        munmap(ptr, sizeof(CI2Shm));
        return NULL;
    }

    return shm;
}

#endif /* CI2PLUS_SHM_H */
