#include "common.h"
#include "functions.h"
#include "findcalls.h"

extern void syscallentry(void);

static struct {
    uint8_t *start;
    int used;
} pools[512];

static volatile LONG poolcount;

uint8_t *newthunk(uint64_t target, int size) {
    static SRWLOCK lock = SRWLOCK_INIT;
    uint8_t *thunk = NULL;
    size = (size + 15) & ~15;
    AcquireSRWLockExclusive(&lock);
    for (int i = 0; !thunk && i < poolcount; i++) {
        int64_t distance = (int64_t)((uint64_t)pools[i].start - target);
        if (distance > -0x70000000ll && distance < 0x70000000ll && pools[i].used + size <= 0x40000) {
            thunk = pools[i].start + pools[i].used;
            pools[i].used += size;
        }
    }
    for (uint64_t offset = 0x10000; !thunk && poolcount < 512 && offset < 0x70000000ull; offset += 0x100000) {
        for (int direction = -1; !thunk && direction <= 1; direction += 2) {
            uint64_t want = (target + (uint64_t)(direction * (int64_t)offset)) & ~0xFFFFull;
            uint8_t *start = VirtualAlloc((void *)want, 0x40000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (start) {
                pools[poolcount].start = start;
                pools[poolcount].used = 64 + size;
                InterlockedIncrement(&poolcount);
                thunk = start + 64;
            }
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return thunk;
}

int intrampoline(uint64_t rip) {
    for (LONG i = 0; i < poolcount; i++) {
        if (rip - (uint64_t)pools[i].start < 0x40000) {
            return 1;
        }
    }
    return 0;
}

DWORD tlsindex(int which) {
    static DWORD slots[2];
    static int ready;
    if (!ready) {
        slots[0] = TlsAlloc();
        slots[1] = TlsAlloc();
        ready = 1;
    }
    return slots[which];
}

static int thunksoff(void) {
    static int value = -1;
    if (value < 0) {
        value = getenv("ROBLOX_NO_THUNKS") != NULL;
    }
    return value;
}

static void writejump(uint8_t *bytes, uint64_t run, uint64_t target) {
    int32_t relative = (int32_t)(target - (run + 5));
    bytes[0] = 0xE9;
    memcpy(bytes + 1, &relative, 4);
}

int jumpsyscall(uint8_t *bytes, uint8_t *run) {
    int back = bytes[-3] == 0x49 && bytes[-2] == 0x89 && bytes[-1] == 0xCA           ? 3
               : bytes[-5] == 0xB8 && !bytes[-2] && bytes[-1] >= 1 && bytes[-1] <= 3 ? 5
                                                                                     : 0;
    if (thunksoff() || !back || bytes[0] != 0x0F || bytes[1] != 0x05) {
        return 0;
    }
    for (int at = 2, gs, flags, length; at < 48; at += length) {
        const uint8_t *code = bytes + at;
        if (!(length = decode(code, 15, &gs, &flags))) {
            break;
        }
        int target = at + length;
        if (code[0] == 0xEB || (code[0] & 0xF0) == 0x70) {
            target += (int8_t)code[1];
        } else if (code[0] == 0xE9 || (code[0] == 0x0F && (code[1] & 0xF0) == 0x80)) {
            int32_t relative;
            memcpy(&relative, code + length - 4, 4);
            target += relative;
        } else {
            continue;
        }
        if (target > -back && target < 2) {
            return 0;
        }
    }
    uint8_t *thunk = newthunk((uint64_t)run, back + 24);
    if (!thunk) {
        return 0;
    }
    uint64_t next = (uint64_t)run + 2, entry = (uint64_t)syscallentry;
    memcpy(thunk, bytes - back, back);
    memcpy(thunk + back, "\x49\xBB", 2);
    memcpy(thunk + back + 2, &next, 8);
    memcpy(thunk + back + 10, "\xFF\x25\0\0\0\0", 6);
    memcpy(thunk + back + 16, &entry, 8);
    writejump(bytes - back, (uint64_t)run - back, (uint64_t)thunk);
    memset(bytes - back + 5, 0xCC, back - 3);
    return 1;
}

static int gsmove(uint8_t *bytes, int reg, int which, int store) {
    int32_t offset = 0x1480 + (int32_t)tlsindex(which) * 8;
    bytes[0] = 0x65;
    bytes[1] = (uint8_t)(0x48 | (reg >> 3) << 2);
    bytes[2] = store ? 0x89 : 0x8B;
    bytes[3] = (uint8_t)(0x04 | (reg & 7) << 3);
    bytes[4] = 0x25;
    memcpy(bytes + 5, &offset, 4);
    return 9;
}

int jumpgs(uint8_t *bytes, uint8_t *run, size_t size) {
    static const uint8_t bytewise[] = {0x00, 0x02, 0x08, 0x0A, 0x10, 0x12, 0x18, 0x1A, 0x20, 0x22,
                                       0x28, 0x2A, 0x30, 0x32, 0x38, 0x3A, 0x84, 0x86, 0x88, 0x8A};
    static const uint8_t lockable[] = {0x00, 0x01, 0x08, 0x09, 0x10, 0x11, 0x18, 0x19, 0x20, 0x21, 0x28, 0x29,
                                       0x30, 0x31, 0x80, 0x81, 0x83, 0x86, 0x87, 0xF6, 0xF7, 0xFE, 0xFF};
    int gs, flags, length = decode(bytes, size, &gs, &flags), at = 1;
    if (thunksoff() || bytes[0] != 0x65 || length < 5 || gs || tlsindex(0) >= 64 || tlsindex(1) >= 64) {
        return 0;
    }
    while (bytes[at] == 0x66 || bytes[at] == 0xF0 || bytes[at] == 0xF2 || bytes[at] == 0xF3) {
        at++;
    }
    int legacy = at - 1, rex = (bytes[at] & 0xF0) == 0x40 ? bytes[at++] : 0, opcode = at, map = 0;
    if ((bytes[at] & 0xF0) == 0x40) {
        return 0;
    }
    if (bytes[at] == 0x0F) {
        at++;
        map = bytes[at] == 0x38 || bytes[at] == 0x3A ? 2 : 1;
        at += map == 2;
    }
    int code = bytes[at++];
    if (!map && (code == 0xC4 || code == 0xC5 || code == 0x62 || code == 0x6E || code == 0x6F || code == 0x8C ||
                 code == 0x8D || code == 0x8E || code == 0xD7 || (code >= 0xA0 && code <= 0xAF))) {
        return 0;
    }
    int locks = !map ? memchr(lockable, code, sizeof lockable) != NULL
                     : map == 1 && memchr("\xAB\xB0\xB1\xB3\xBA\xBB\xC0\xC1\xC7", code, 9) != NULL;
    uint8_t previous = bytes[-1];
    if (previous == 0x66 || previous == 0x67 || (previous == 0xF0 && locks) ||
        ((previous == 0xF2 || previous == 0xF3) && map)) {
        return 0;
    }
    int modrmat = at, modrm = bytes[at++], mod = modrm >> 6, rm = modrm & 7;
    int reg = ((modrm >> 3) & 7) | (rex & 4) << 1, base = rm | (rex & 1) << 3, index = -1, scale = 0;
    int32_t offset = 0;
    if (mod == 3 || (mod == 0 && rm == 5) || (!map && code == 0xFF && (reg & 7) >= 2 && (reg & 7) <= 5)) {
        return 0;
    }
    if (rm == 4) {
        int sib = bytes[at++];
        scale = sib >> 6;
        index = ((sib >> 3) & 7) | (rex & 2) << 2;
        index = index == 4 ? -1 : index;
        base = mod == 0 && (sib & 7) == 5 ? -1 : (sib & 7) | (rex & 1) << 3;
    }
    if (mod == 1) {
        offset = (int8_t)bytes[at++];
    } else if (mod == 2 || base < 0) {
        memcpy(&offset, bytes + at, 4);
        at += 4;
    }
    if (base >= 0 && (offset || (base & 7) == 5)) {
        return 0;
    }
    int immediate = length - at;
    int highbyte = !rex && reg >= 4 &&
                   ((!map && memchr(bytewise, code, sizeof bytewise)) || (map == 1 && (code == 0xB0 || code == 0xC0)));
    if (immediate < 0 || immediate == 3 || immediate > 4 || highbyte) {
        return 0;
    }
    int fast = !legacy && reg != 4 && reg != base && reg != index &&
               ((!map && (code == 0x8B || code == 0x63)) ||
                (map == 1 && (code == 0xB6 || code == 0xB7 || code == 0xBE || code == 0xBF)));
    int temp = fast ? reg : 11;
    while (!fast && (temp == reg || temp == base || temp == index)) {
        temp--;
    }
    uint8_t thunk[96];
    int count = fast ? 0 : gsmove(thunk, temp, 1, 1);
    count += gsmove(thunk + count, temp, 0, 0);
    if (base >= 0) {
        thunk[count++] = (uint8_t)(0x48 | (temp >> 3) << 2 | (temp >> 3) << 1 | base >> 3);
        thunk[count++] = 0x8D;
        thunk[count++] = (uint8_t)(0x04 | (temp & 7) << 3);
        thunk[count++] = (uint8_t)((temp & 7) << 3 | (base & 7));
    }
    memcpy(thunk + count, bytes + 1, legacy);
    count += legacy;
    int prefix = 0x40 | (rex & 8) | (reg >> 3) << 2 | (index >= 8) << 1 | temp >> 3;
    if (rex || prefix != 0x40) {
        thunk[count++] = (uint8_t)prefix;
    }
    memcpy(thunk + count, bytes + opcode, modrmat - opcode);
    count += modrmat - opcode;
    int sib = index >= 0 || (temp & 7) == 4;
    thunk[count++] = (uint8_t)(0x80 | (modrm & 0x38) | (sib ? 4 : temp & 7));
    if (sib) {
        thunk[count++] = (uint8_t)((index >= 0 ? scale << 6 | (index & 7) << 3 : 0x20) | (temp & 7));
    }
    memcpy(thunk + count, &offset, 4);
    count += 4;
    memcpy(thunk + count, bytes + length - immediate, immediate);
    count += immediate;
    if (!fast) {
        count += gsmove(thunk + count, temp, 1, 0);
    }
    uint8_t *out = newthunk((uint64_t)run, count + 5);
    if (!out) {
        return 0;
    }
    memcpy(out, thunk, count);
    writejump(out + count, (uint64_t)out + count, (uint64_t)run + length);
    writejump(bytes, (uint64_t)run, (uint64_t)out);
    memset(bytes + 5, 0xCC, length - 5);
    return length;
}
