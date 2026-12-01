/* rmdisk.c - ATAPI direct-access drives with removable media (LS-120 / LS-240 SuperDisk, ZIP)
   on IDE and AHCI: block devices with 512-byte sectors (READ/WRITE(10)), medium tracking
   (TEST UNIT READY, unit attention), write protection, eject. Windows 95/98/ME: a SCSI disk
   DCB of WINDISK.PDR, whose SRBs come here (6-byte commands become the 10-byte ones ATAPI
   has); the BIOS floppy drive the BIOS made of the drive (A:, B:) is served from here too
   (platvxd.c, INT 13h). */
#include "core.h"

#define MAXRD 4

struct rmdisk {
    struct blkdev bd;
    cd_packet_fn packet;
    void *priv;
    u8 media;               /* medium present, capacity known */
    u8 gen;                 /* counts medium changes */
    u8 bchg;                /* BIOS change line: a change since INT 13h AH=16h last asked */
    u8 key, asc, ascq;      /* sense of the last check condition */
    u8 lkey, lasc;          /* the last "not ready" sense logged */
    u8 fails;
    u8 geomgen;             /* gen of the BIOS geometry below */
    u8 heads, spt, ftype;
    u16 cyls;
    u32 checked;            /* plat_ms() of the last TEST UNIT READY */
    u8 *small;              /* 256 bytes of pool memory */
    u8 *sec;                /* 512 bytes: the boot sector for the BIOS geometry */
};

static struct rmdisk *rds[MAXRD];

static u32 be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static void put_be32(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}

static void gone(struct rmdisk *r)
{
    if (r->media) {
        r->gen++;
        r->bchg = 1;
    }
    r->media = 0;
    r->bd.present = 0;
}

/* one command; a check condition fetches the sense data. 0 ok, 1 check condition, -1 error */
static int cmd(struct rmdisk *r, const u8 *cdb, void *buf, u32 len, u32 ms)
{
    u8 rs[12];
    int x = r->packet(r->priv, cdb, buf, len, ms);
    if (x != 1) return x;
    memset(rs, 0, sizeof(rs));
    rs[0] = 0x03;               /* REQUEST SENSE */
    rs[4] = 18;
    memset(r->small, 0, 18);
    if (r->packet(r->priv, rs, r->small, 18, 2000) == 0) {
        r->key = r->small[2] & 0x0F;
        r->asc = r->small[12];
        r->ascq = r->small[13];
    } else {
        r->key = 0x02;
        r->asc = r->ascq = 0;
    }
    if (r->key == 0x06) {       /* unit attention: medium changed or drive reset */
        gone(r);
        r->bchg = 1;
    }
    return 1;
}

/* the medium: capacity, block size, write protection */
static int identify(struct rmdisk *r)
{
    u8 c[12];
    u32 bs;
    memset(c, 0, sizeof(c));
    c[0] = 0x25;                /* READ CAPACITY */
    if (cmd(r, c, r->small, 8, 5000)) {
        kprintf("rmdisk: %s: no capacity (sense %x/%02x/%02x)\n", r->bd.model, r->key, r->asc, r->ascq);
        return -1;
    }
    bs = be32(r->small + 4);
    if (bs != 512) {
        kprintf("rmdisk: %s: %lu-byte blocks, not supported\n", r->bd.model, bs);
        return -1;
    }
    r->bd.sectors = be32(r->small) + 1;
    memset(c, 0, sizeof(c));
    c[0] = 0x5A;                /* MODE SENSE(10), all pages: the header's write protect bit */
    c[2] = 0x3F;
    c[8] = 8;
    memset(r->small, 0, 8);
    r->bd.wprot = cmd(r, c, r->small, 8, 5000) == 0 && (r->small[3] & 0x80);
    return 0;
}

/* medium state; 0 = ready, -2 none (or not usable) */
static int ready(struct rmdisk *r, int force)
{
    u8 c[12];
    int i, x = -1;
    u32 now = plat_ms(), start = now;
    if (!force && r->media && now - r->checked < 1000) return 0;
    if (!force && !r->media && r->checked && now - r->checked < 500) return -2;
    memset(c, 0, sizeof(c));
    for (i = 0; i < 40; i++) {
        x = cmd(r, c, NULL, 0, 5000);           /* TEST UNIT READY */
        if (x == 0) break;
        if (x != 1) break;
        if (r->key == 0x06) continue;           /* the change is noted, ask again */
        /* becoming ready (a disk just inserted spins up): wait up to 5 seconds */
        if (r->key == 0x02 && r->asc == 0x04 && plat_ms() - start < 5000) {
            mdelay(100);
            continue;
        }
        break;
    }
    r->checked = plat_ms();
    if (x) {
        if (r->media && !(x == 1 && r->key == 0x02 && r->asc == 0x3A) && ++r->fails < 3) return 0;
        r->fails = 0;
        if (x == 1 && (r->key != r->lkey || r->asc != r->lasc)) {
            r->lkey = r->key;
            r->lasc = r->asc;
            kprintf("rmdisk: %s: not ready (sense %x/%02x/%02x)\n", r->bd.model, r->key, r->asc, r->ascq);
        }
        gone(r);
        return -2;
    }
    r->fails = 0;
    if (!r->media) {
        if (identify(r)) return -2;
        r->media = 1;
        r->bd.present = 1;
        r->bchg = 1;
        kprintf("rmdisk: %s: medium, %lu sectors%s\n", r->bd.model, (u32)r->bd.sectors,
                r->bd.wprot ? ", write protected" : "");
    }
    return 0;
}

static int rd_rw(struct blkdev *d, u64 lba, u32 cnt, void *buf, int wr)
{
    struct rmdisk *r = d->priv;
    u8 c[12];
    int x;
    if (ready(r, 0)) return -2;
    if (wr && r->bd.wprot) return -3;
    memset(c, 0, sizeof(c));
    c[0] = wr ? 0x2A : 0x28;                    /* WRITE(10) / READ(10) */
    put_be32(c + 2, (u32)lba);
    c[7] = (u8)(cnt >> 8);
    c[8] = (u8)cnt;
    x = cmd(r, c, buf, cnt * 512 | (wr ? CDP_OUT : 0), 30000);
    if (x == 1 && !r->media) return -2;
    if (x == 1 && r->key == 0x07) {             /* data protect */
        r->bd.wprot = 1;
        return -3;
    }
    return x ? -1 : 0;
}

static int rd_flush(struct blkdev *d)
{
    (void)d;
    return 0;
}

static int rd_ready_op(struct blkdev *d)
{
    return ready(d->priv, 1);
}

static struct blkops rd_ops = { rd_rw, rd_flush, rd_ready_op };

struct blkdev *rd_register(const char *model, const char *serial, u8 kind, u32 key, cd_packet_fn packet, void *priv)
{
    struct rmdisk *r;
    int slot;
    for (slot = 0; slot < MAXRD && rds[slot]; slot++) ;
    if (slot == MAXRD) return NULL;
    r = kmalloc(sizeof(*r));
    r->small = kmalloc_align(256, 256);
    r->sec = kmalloc_align(512, 16);
    r->packet = packet;
    r->priv = priv;
    r->bd.ops = &rd_ops;
    r->bd.priv = r;
    r->bd.kind = kind;
    r->bd.rmdisk = 1;
    r->bd.removable = 1;
    r->bd.ssize = 512;
    r->bd.maxxfer = 128;
    r->bd.key = key;
    r->geomgen = 0xFF;
    strlcpy(r->bd.model, model, sizeof(r->bd.model));
    strlcpy(r->bd.serial, serial, sizeof(r->bd.serial));
    r->bd.key2 = crc32(0x524D0000UL, serial, strlen(serial));
    rds[slot] = r;
    ready(r, 1);
    r->bchg = 1;
    kprintf("rmdisk%d: %s%s\n", slot, model, r->media ? "" : ", no medium");
    blk_register(&r->bd);
    return &r->bd;
}

static struct rmdisk *rd_of(struct blkdev *d)
{
    int i;
    for (i = 0; i < MAXRD; i++)
        if (rds[i] && &rds[i]->bd == d) return rds[i];
    return NULL;
}

/* Windows 9x port driver: one SCSI command of the SCSI'izer (len | CDP_OUT for data out, at
   most BOUNCE_SIZE, buf in any memory). ATAPI has no 6-byte READ, WRITE, MODE SENSE and
   MODE SELECT: they go as their 10-byte forms. 0 ok, 1 check condition (sense), -1 error */
int rd_command(struct blkdev *d, const u8 *cdb, void *buf, u32 len, u8 *sense)
{
    struct rmdisk *r = rd_of(d);
    u32 out = len & CDP_OUT, dlen, ms = 60000;
    u8 c[12];
    int x, conv = 0;
    len &= ~CDP_OUT;
    if (!r || len > BOUNCE_SIZE) return -1;      /* bounce has room for the 4 more bytes */
    memset(c, 0, sizeof(c));
    memcpy(c, cdb, 12);
    dlen = len;
    switch (cdb[0]) {
    case 0x08: case 0x0A: {                     /* READ(6), WRITE(6) */
        u32 lba = ((u32)(cdb[1] & 0x1F) << 16) | ((u32)cdb[2] << 8) | cdb[3], n = cdb[4] ? cdb[4] : 256;
        memset(c, 0, sizeof(c));
        c[0] = cdb[0] == 0x08 ? 0x28 : 0x2A;
        put_be32(c + 2, lba);
        c[7] = (u8)(n >> 8);
        c[8] = (u8)n;
        break;
    }
    case 0x1A:                                  /* MODE SENSE(6) */
        memset(c, 0, sizeof(c));
        c[0] = 0x5A;
        c[1] = cdb[1] & 0x08;
        c[2] = cdb[2];
        dlen = len + 4;
        c[7] = (u8)(dlen >> 8);
        c[8] = (u8)dlen;
        conv = 1;
        break;
    case 0x15:                                  /* MODE SELECT(6) */
        memset(c, 0, sizeof(c));
        c[0] = 0x55;
        c[1] = cdb[1] & 0x11;
        dlen = len + 4;
        c[7] = (u8)(dlen >> 8);
        c[8] = (u8)dlen;
        conv = 2;
        break;
    case 0x04:                                  /* FORMAT UNIT */
        ms = 1800000UL;
        break;
    }
    if (dlen) {
        memset(bounce, 0, dlen);
        if (out && conv == 2 && len >= 4) {
            /* parameter header (6) -> (10): medium type, device specific, block descriptor length */
            bounce[2] = ((u8 *)buf)[1];
            bounce[3] = ((u8 *)buf)[2];
            bounce[7] = ((u8 *)buf)[3];
            memcpy(bounce + 8, (u8 *)buf + 4, len - 4);
        } else if (out) {
            memcpy(bounce, buf, len);
        }
    }
    x = cmd(r, c, dlen ? bounce : NULL, dlen | out, ms);
    if (x == 0 && len && !out) {
        if (conv == 1) {
            u32 ml = ((u32)bounce[0] << 8) | bounce[1];     /* bytes after the length field */
            u8 *o = buf;
            o[0] = (u8)(ml >= 6 ? MIN(ml - 6 + 3, 255) : 3);
            o[1] = bounce[2];
            o[2] = bounce[3];
            o[3] = bounce[7];
            if (len > 4) memcpy(o + 4, bounce + 8, len - 4);
        } else {
            memcpy(buf, bounce, len);
        }
    }
    if (x == 1 && sense) {
        memset(sense, 0, 18);
        sense[0] = 0x70;
        sense[2] = r->key;
        sense[7] = 10;
        sense[12] = r->asc;
        sense[13] = r->ascq;
    }
    if (x == 0) {
        if (cdb[0] == 0x1B && (cdb[4] & 3) == 2) gone(r);   /* ejected */
        else if (cdb[0] == 0x00 && !r->media) ready(r, 1);  /* TEST UNIT READY: a new medium */
    }
    return x;
}

/* the medium for the BIOS floppy drive (INT 13h): 0 ready, 0x80 none (not ready), 0x0C
   unusable medium. *chg: a change since the last call with take set (AH=16h) */
int rd_bios_state(struct blkdev *d, int take, int *chg)
{
    struct rmdisk *r = rd_of(d);
    int x;
    if (!r) return 0x80;
    x = ready(r, 0);
    if (chg) *chg = r->bchg;
    if (take) r->bchg = 0;
    if (x) return 0x80;
    return 0;
}

/* the BIOS geometry of the medium: that of its FAT boot sector (DOS computes the cylinder,
   head and sector of its INT 13h calls with it), else the BIOS's for the standard
   capacities (SeaBIOS atapi_floppy_geometry) */
int rd_bios_geom(struct blkdev *d, u16 *cyls, u8 *heads, u8 *spt, u8 *type)
{
    struct rmdisk *r = rd_of(d);
    u32 n;
    if (!r || ready(r, 0)) return -1;
    if (r->geomgen != r->gen) {
        u8 *s = r->sec;
        n = (u32)r->bd.sectors;
        r->heads = 2;
        r->spt = 18;
        r->ftype = 0x10;
        if (n == 1440) r->spt = 9, r->ftype = 3;
        else if (n == 2880) r->ftype = 4;
        else if (n == 246528) r->heads = 8, r->spt = 32;
        else r->heads = 64, r->spt = 32;
        if (!blk_read_abs(&r->bd, 0, 1, s) && s[11] == 0 && s[12] == 2) {
            u16 bs = *(u16 *)(s + 24), bh = *(u16 *)(s + 26);
            if (bs >= 1 && bs <= 63 && bh >= 1 && bh <= 255) {
                r->spt = (u8)bs;
                r->heads = (u8)bh;
            }
        }
        r->cyls = (u16)MIN(n / ((u32)r->heads * r->spt), 1024);
        if (!r->cyls) r->cyls = 1;
        r->geomgen = r->gen;
    }
    *cyls = r->cyls;
    *heads = r->heads;
    *spt = r->spt;
    *type = r->ftype;
    return 0;
}
