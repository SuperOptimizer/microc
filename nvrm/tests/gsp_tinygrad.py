# tests/gsp_tinygrad.py TINYGRAD LIBFAKECARD FIRMWARE-DIR LOG [golden]: tinygrad's own start of a GB20x (tinygrad/runtime/support/nv)
# on the card of tests/fakecard.c, with the firmware in a directory; what the card was told goes to LOG, for
# `t_gsp compare`. tests/gsp_compare.sh runs it.
import ctypes, pathlib, sys
grad, lib, fw, log, *what = sys.argv[1:]
sys.path.insert(0, grad)
from tinygrad.runtime.support.memory import AddrSpace, MMIOInterface
from tinygrad.runtime.support.nv import ip
from tinygrad.runtime.support.nv.nvdev import NVDev
from tinygrad.runtime.autogen import nv_570 as nv_gpu, pci

c = ctypes.CDLL(lib)
P, U = ctypes.c_void_p, ctypes.c_uint32
c.fake_new.restype = c.fake_dma.restype = c.fake_window.restype = P
c.fake_rd.restype = c.fake_cfg.restype = U
c.fake_rd.argtypes, c.fake_wr.argtypes, c.fake_cfg.argtypes = [P, U], [P, U, U], [P, U, U]
c.fake_master.argtypes, c.fake_reset.argtypes = [P, ctypes.c_int], [P]
c.fake_dma.argtypes = [P, ctypes.c_size_t, ctypes.c_int, ctypes.POINTER(ctypes.c_uint64)]
c.fake_window.argtypes = [P]
c.fake_get.argtypes, c.fake_log.argtypes = [P, ctypes.c_char_p], [P, ctypes.c_char_p]
c.fake_set.argtypes = [P, ctypes.c_char_p, U]
card = c.fake_new()

class Regs:
    nbytes = 16 << 20
    def __getitem__(self, i): return c.fake_rd(card, i * 4)
    def __setitem__(self, i, v): c.fake_wr(card, i * 4, v)

class Card:
    pcibus = "0000:01:00.0"
    def __init__(self): # BAR1: a small window, so that everything is in system memory
        self.vram = MMIOInterface(c.fake_window(card), 256 << 20)
        self.command = 0
    def map_bar(self, bar, off=0, addr=0, size=None, fmt='B'): return Regs() if bar == 0 else self.vram
    def bar_info(self, bar): return {0: 0xf4000000, 1: 0x6000000000, 3: 0x6400000000}[bar], 1 << 24
    def read_config(self, off, n): return self.command if off == pci.PCI_COMMAND else c.fake_cfg(card, off, n)
    def write_config_flush(self, off, v, n):
        assert off == pci.PCI_COMMAND
        self.command = v
        c.fake_master(card, bool(v & pci.PCI_COMMAND_MASTER))
    def reset(self): c.fake_reset(card)
    def alloc_sysmem(self, size, vaddr=0, contiguous=False):
        n = (size + 4095) // 4096
        page = (ctypes.c_uint64 * n)()
        return MMIOInterface(c.fake_dma(card, n * 4096, 1, page), n * 4096), list(page)

ip.fetch_nv_fw = lambda arch, name, sha256: next(pathlib.Path(fw).glob(name.split("-")[0] + "-*.bin")).read_bytes()

def objects(self): # the first of what init_golden_image does; the rest is about channels. And pages, the same as in t_gsp.c
    self.rpc_rm_alloc(hParent=0, hClass=0, params=nv_gpu.NV0000_ALLOC_PARAMETERS())
    dev = self.rpc_rm_alloc(hParent=self.priv_root, hClass=nv_gpu.NV01_DEVICE_0, params=nv_gpu.NV0080_ALLOC_PARAMETERS(hClientShare=self.priv_root))
    sub = self.rpc_rm_alloc(hParent=dev, hClass=nv_gpu.NV20_SUBDEVICE_0, params=nv_gpu.NV2080_ALLOC_PARAMETERS())
    info = self.rpc_rm_control(sub, nv_gpu.NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE, nv_gpu.NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS())
    assert info.numEntries == 6
    space, mm, M = self.rpc_rm_alloc(hParent=dev, hClass=nv_gpu.FERMI_VASPACE_A, params=nv_gpu.NV_VASPACE_ALLOCATION_PARAMETERS()), self.nvdev.mm, 1 << 20
    va = mm.alloc_vaddr(512 * M)
    p = nv_gpu.struct_NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS(pageSize=512 * M, numLevelsToCopy=3, virtAddrLo=va, virtAddrHi=va + 512 * M - 1)
    for i, t in enumerate(mm.page_tables(va, size=512 * M)):
        p.levels[i] = nv_gpu.struct_NV90F1_CTRL_VASPACE_COPY_SERVER_RESERVED_PDES_PARAMS_level(physAddress=t.paddr,
            size=mm.pte_cnt[0] * 8 if i == 0 else 0x1000, pageShift=mm.pte_covers[i].bit_length() - 1, aperture=1)
    self.rpc_rm_control(hObject=space, cmd=nv_gpu.NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES, params=p)
    for va, at, size, host in [(0x2000000000, 0x40000000, 0x60000000, 0), (0x2080200000, 0x80200000, 6 * M, 0), (0x20c0001000, 0x90005000, 3 * M, 0),
                               (0x2100000000, 0x300000000, 4 * M, 1), (0x3fffff8000, 0xa0001000, 0x10000, 0), (0xf0000123456000, 0xb0001000, 0x1000, 0)]:
        mm.map_range(va, size, [(at, size)], aspace=AddrSpace.SYS if host else AddrSpace.PHYS, uncached=bool(host))
    mm.map_range(0x2200000000, 30 * 0x1000, [(0x500123000 + i * 0x2000, 0x1000) for i in range(30)], aspace=AddrSpace.SYS, snooped=True, uncached=True)
    self.rpc_set_page_directory(device=dev, hVASpace=space, pdir_paddr=mm.root_page_table.paddr)
def golden(self): # tinygrad's own, with the GB20x's own class of channels (it takes the GB10x's, which is there, too)
    self.gpfifo_class = nv_gpu.BLACKWELL_CHANNEL_GPFIFO_B
    c.fake_set(card, b"calls", 1), c.fake_log(card, log.encode())
    theirs(self)
    c.fake_log(card, None)
theirs = ip.NV_GSP.init_golden_image

ip.NV_GSP.init_golden_image = golden if what else objects
if not what: c.fake_log(card, log.encode())
NVDev(Card()).fini()
c.fake_log(card, None)
sys.exit(c.fake_get(card, b"bad") != 0)
