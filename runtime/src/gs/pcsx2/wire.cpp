// Part of ps2-native-recomp, GPL-3.0-or-later.
// Connects PCSX2's graphics part to our drawing thread (gs/backend.hpp). Every call here comes on that thread.
#include "gs/backend.hpp"
#include "ps2_loss.h"
#include "gs/gs.hpp"
#include "gs/pcsx2/game_list.hpp"
#include "gs/pcsx2/pcsx2_gs.hpp"
#include "ps2/video.hpp"

#include "Config.h"
#include "GS/GS.h"
#include "GS/GSState.h"
#include "GS/GSUtil.h"
#include "GS/Renderers/Common/GSDevice.h"
#include "GS/Renderers/Common/GSRenderer.h"
#include "GS/Renderers/HW/GSTextureCache.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "PerformanceMetrics.h"
#include "SaveState.h"
#include "VMManager.h"

#include "common/AlignedMalloc.h"
#include "common/FileSystem.h"
#include "common/Path.h"
#include "common/StringUtil.h"
#ifdef _WIN32
#include "common/RedtapeWindows.h"
#include "GS/Renderers/DX11/GSDevice11.h"
#include <cstddef>
#else
#include <sys/mman.h>
#endif

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

// The depth round trip's copy of a depth target, the size of the target's texture, so that it is read at the same samples.
struct TripCopy
{
	GSTexture* texture = nullptr;
	bool ready = false;
	float scale = 1.0f;
	GSVector2i size = {};
	GSVector4i rect = {};
	u32 bp = 0, bw = 0, psm = 0; // the download's
	u32 target_psm = 0;
	u32 mask = 0;          // the bits of a 32-bit pixel the target holds; the others come from local memory
	std::vector<u8> under; // the download's pixels in local memory, when mask leaves some out
};

// A friend of PCSX2's GSState, GSClut and GSTextureCache (pcsx2-gs/CHANGES.txt): what its own states leave out, and the depth
// round trip.
struct PS2GSStateAccess
{
	struct Strips; // strips.hpp
	struct Extent;
	struct Sum;

	using Target = GSTextureCache::Target;

	static u32 psm_of(const Target& t) { return t.m_32_bits_fmt && t.m_TEX0.PSM > PSMZ24 ? static_cast<u32>(PSMZ32) : t.m_TEX0.PSM; }

	// The one depth target that holds this rectangle, at the same address, width and format. Null when there is none, or when more than
	// one thing on the card lies on that memory: then the normal way sorts it out. `write`: pictures count too.
	static Target* depth_target(u32 bp, u32 bw, u32 psm, const GSVector4i& r, bool write)
	{
		Target* found = nullptr;
		for (Target* t : g_texture_cache->m_dst[GSTextureCache::DepthStencil])
		{
			if (!t->Overlaps(bp, bw, psm, r))
				continue;
			const u32 own = psm_of(*t);
			if (found || t->m_TEX0.TBP0 != bp || t->m_TEX0.TBW != bw || !(own == psm || (psm == PSMZ32 && own == PSMZ24)))
				return nullptr;
			found = t;
		}
		if (!found || !found->m_texture || r.z > found->m_unscaled_size.x || r.w > found->m_unscaled_size.y)
			return nullptr;
		if (write)
			for (Target* t : g_texture_cache->m_dst[GSTextureCache::RenderTarget])
				if (GSUtil::HasSharedBits(psm, t->m_TEX0.PSM) && t->Overlaps(bp, bw, psm, r))
					return nullptr;
		return found;
	}

	static u32 mask_of(const Target& t)
	{
		return (t.m_valid_rgb ? 0x00FFFFFFu : 0) | (t.m_valid_alpha_low ? 0x0F000000u : 0) | (t.m_valid_alpha_high ? 0xF0000000u : 0);
	}

	static void update(Target& t, const GSVector4i& r)
	{
		if (!t.m_dirty.empty() && !t.m_dirty.GetTotalRect(t.m_TEX0, t.m_unscaled_size).rintersect(r).rempty())
			t.Update();
	}

	static std::vector<u8> in_memory(GSState& g, u32 bp, u32 bw, u32 psm, const GSVector4i& r, u32 bytes)
	{
		GIFRegBITBLTBUF buf = {};
		buf.SBP = bp, buf.SBW = bw, buf.SPSM = psm;
		GIFRegTRXPOS pos = {};
		pos.SSAX = r.x, pos.SSAY = r.y;
		GIFRegTRXREG reg = {};
		reg.RRW = r.width(), reg.RRH = r.height();
		std::vector<u8> out(bytes + 64);
		int x = r.x, y = r.y;
		g.m_mem.ReadImageX(x, y, out.data(), bytes, buf, pos, reg);
		return out;
	}

	static void copy(GSTexture* from, GSTexture* to, const GSVector4i& r, float scale)
	{
		const GSVector4 px = GSVector4(r) * GSVector4(scale);
		g_gs_device->StretchRectAuto(from, px / GSVector4(from->GetSize()).xyxy(), to, px, Nearest);
	}

	// Instead of InitReadFIFO and ReadFIFO. Only when those would take every pixel from the target (it has been drawn all over since the
	// last download): what PCSX2 takes from local memory stays its own business.
	static bool trip_save(GSState& g, TripCopy& c, GIFRegBITBLTBUF buf, GIFRegTRXPOS pos, GIFRegTRXREG reg, u32 bytes)
	{
		c.ready = false;
		auto& tr = g.m_tr;
		const auto& e = g.m_env;
		if (!GSIsHardwareRenderer() || GSConfig.UserHacks_DisableDepthSupport || GSConfig.HWDownloadMode != GSHardwareDownloadMode::Enabled ||
			e.TRXDIR.XDIR != 1 || tr.write || tr.total || e.BITBLTBUF.SBP != buf.SBP || e.BITBLTBUF.SBW != buf.SBW || e.BITBLTBUF.SPSM != buf.SPSM ||
			e.TRXPOS.SSAX != pos.SSAX || e.TRXPOS.SSAY != pos.SSAY || e.TRXREG.RRW != reg.RRW || e.TRXREG.RRH != reg.RRH ||
			tr.x != static_cast<int>(pos.SSAX) || tr.y != static_cast<int>(pos.SSAY))
			return false;
		const GSVector4i r(pos.SSAX, pos.SSAY, pos.SSAX + reg.RRW, pos.SSAY + reg.RRH);
		const u32 bp = buf.SBP, bw = buf.SBW, psm = buf.SPSM;
		g.CheckWriteOverlap(false, true); // draws what is still waiting, as a download does
		Target* t = depth_target(bp, bw, psm, r, false);
		if (!t || GSLocalMemory::m_psm[psm].info.bn(r.z - 1, r.w - 1, bp, bw) > t->m_end_block || !r.rintersect(t->m_drawn_since_read).eq(r))
			return false;
		const u32 mask = psm == PSMZ32 ? mask_of(*t) & (psm_of(*t) == PSMZ24 ? 0x00FFFFFFu : ~0u) : ~0u;
		if (!mask || !mask_of(*t))
			return false;
		update(*t, r);
		const GSVector2i size = t->m_texture->GetSize();
		if (c.texture && (c.texture->GetWidth() != size.x || c.texture->GetHeight() != size.y))
			trip_free(c);
		if (!c.texture && !(c.texture = g_gs_device->CreateDepthStencil(size.x, size.y, false)))
			return false;
		int len = static_cast<int>(bytes);
		if (!tr.Update(tr.w, tr.h, GSLocalMemory::m_psm[psm].trbpp, len) || tr.total != static_cast<int>(bytes))
		{
			tr.total = 0;
			return false;
		}
		copy(t->m_texture, c.texture, r, t->m_scale);
		c.under = mask == ~0u ? std::vector<u8>() : in_memory(g, bp, bw, psm, r, bytes);
		c.scale = t->m_scale;
		c.size = size;
		c.rect = r;
		c.bp = bp, c.bw = bw, c.psm = psm, c.target_psm = psm_of(*t), c.mask = mask;
		c.ready = true;
		tr.end = tr.total;
		g.m_env.TRXDIR.XDIR = 3;
		return true;
	}

	// As GSTextureCache::Read, from the copy into the download's bytes instead of local memory.
	static bool trip_read(const TripCopy& c, u8* out, u32 bytes)
	{
		const int w = c.rect.width(), h = c.rect.height();
		const bool wide = c.psm == PSMZ32;
		const u32 row = static_cast<u32>(w) * (wide ? 4 : 2);
		if (!c.ready || row * h != bytes)
			return false;
		const GSTexture::Format format = wide ? GSTexture::Format::UInt32 : GSTexture::Format::UInt16;
		const GSVector4i all(0, 0, w, h);
		std::unique_ptr<GSDownloadTexture> down = g_gs_device->CreateDownloadTexture(w, h, format);
		GSTexture* tmp = down ? g_gs_device->CreateRenderTarget(w, h, format, false) : nullptr;
		if (!tmp)
			return false;
		// the same samples as GSTextureCache::Read (see there)
		const float behind = (GSConfig.UserHacks_HalfPixelOffset == GSHalfPixelOffset::Native && c.scale > 1.0f) ? 0.25f : 0.0f;
		g_gs_device->StretchRect(c.texture, (GSVector4(c.rect) * GSVector4(c.scale) + GSVector4(behind)) / GSVector4(c.size).xyxy(), tmp, GSVector4(all),
			wide ? ShaderConvert::DEPTH32_TO_32_BITS : ShaderConvert::DEPTH32_TO_16_BITS, Nearest);
		down->CopyFromTexture(all, tmp, all, 0, true);
		g_gs_device->Recycle(tmp);
		down->Flush();
		if (!down->Map(all))
			return false;
		for (int y = 0; y < h; y++)
			std::memcpy(out + row * y, down->GetMapPointer() + down->GetMapPitch() * y, row);
		down->Unmap();
		if (c.mask != ~0u)
			for (u32 i = 0; i < bytes; i += 4)
			{
				u32 a, b;
				std::memcpy(&a, out + i, 4);
				std::memcpy(&b, c.under.data() + i, 4);
				a = (a & c.mask) | (b & ~c.mask);
				std::memcpy(out + i, &a, 4);
			}
		return true;
	}

	// Instead of GSState::Write with the whole image. Local memory keeps its old depth, as after a draw: the target counts as drawn.
	static bool trip_restore(GSState& g, const TripCopy& c, GIFPath& path, u32 qwc)
	{
		auto& tr = g.m_tr;
		const auto& e = g.m_env;
		const GSVector4i r = c.rect;
		if (!c.ready || path.nloop < qwc || path.tag.FLG < GIF_FLG_IMAGE || e.TRXDIR.XDIR != 0 || !tr.write || tr.total || tr.end ||
			tr.m_blit.DBP != c.bp || tr.m_blit.DBW != c.bw || tr.m_blit.DPSM != c.psm || !tr.rect.eq(r) ||
			e.BITBLTBUF.U64 != tr.m_blit.U64 || e.TRXPOS.U64 != tr.m_pos.U64 || e.TRXREG.U64 != tr.m_reg.U64)
			return false;
		g.CheckWriteOverlap(true, false);
		Target* t = depth_target(c.bp, c.bw, c.psm, r, true);
		if (!t || psm_of(*t) != c.target_psm || t->m_scale != c.scale)
			return false;
		const u32 bytes = qwc * 16;
		if (c.mask != ~0u)
		{
			// the bits the target does not hold: only while local memory still has those of the download
			if (c.target_psm != PSMZ24 || c.mask != 0x00FFFFFFu || !t->m_valid_rgb)
				return false;
			const std::vector<u8> now = in_memory(g, c.bp, c.bw, c.psm, r, bytes);
			for (u32 i = 3; i < bytes; i += 4)
				if (now[i] != c.under[i])
					return false;
		}
		int len = static_cast<int>(bytes);
		if (!tr.Update(tr.w, tr.h, GSLocalMemory::m_psm[c.psm].trbpp, len) || tr.total != static_cast<int>(bytes))
		{
			tr.total = 0;
			return false;
		}
		// what InvalidateVideoMem does for a write, but for the target, which gets the depth itself
		g_texture_cache->InvalidateVideoMem(g.m_mem.GetOffset(c.bp, c.bw, c.psm), r, false);
		if (g_texture_cache->GetTemporaryZ() && g_texture_cache->GetTemporaryZInfo().ZBP == c.bp)
			g_texture_cache->InvalidateTemporaryZ();
		update(*t, r);
		copy(c.texture, t->m_texture, r, c.scale);
		if (c.mask == ~0u)
			t->m_valid_rgb = t->m_valid_alpha_low = t->m_valid_alpha_high = true;
		t->UpdateValidity(r, false);
		t->m_drawn_since_read = t->m_drawn_since_read.rempty() ? r : t->m_drawn_since_read.runion(r);
		t->readbacks_since_draw = 0;
		GSState::s_last_transfer_draw_n = GSState::s_n;
		GSState::s_transfer_n++;
		tr.start = tr.end = tr.total;
		g.m_env.TRXDIR.XDIR = 3;
		path.nloop -= qwc;
		return true;
	}

	// The shape and the image pieces that still wait would go to the graphics card.
	static void forget_waiting(GSState& g)
	{
		g.m_index->tail = 0;
		g.m_tr.start = g.m_tr.end;
	}

	static void trip_free(TripCopy& c)
	{
		if (c.texture)
			g_gs_device->Recycle(c.texture);
		c.texture = nullptr;
		c.ready = false;
	}

	// The buffers pictures are read back through. PCSX2 keeps them when it opens a new device after a loss, but they belong to the old one: a single one
	// kept a lost Direct3D 11 device alive with all its memory while the classic renderer started.
	static void downloads_free(GSTextureCache& tc)
	{
		tc.m_color_download_texture.reset();
		tc.m_uint16_download_texture.reset();
		tc.m_uint32_download_texture.reset();
	}

	using State = ps2::gs::State;
	using Extras = ps2::gs::Extras;

	static bool indexed(u64 tex0) { return ((tex0 >> 20) & 7) == 3 || ((tex0 >> 20) & 7) == 4; }

	// The colour table. PCSX2 keeps 512 halves: a 32-bit colour's low half at its number, the high half 256 further on; a 16-bit one at
	// CSA * 16 + its number. Ours (State::clut) has a word for each colour, where the painter's textures look for it.
	template <typename Copy>
	static void each_colour16(const State& s, Copy copy)
	{
		const int now = (s.prim >> 9) & 1;
		for (const int i : {1 - now, now}) // the one in use last, so that it wins
		{
			const u64 tex0 = s.ctx[i].tex0;
			const u32 format = (tex0 >> 51) & 0xF, csa = (tex0 >> 56) & 0x1F;
			if (!indexed(tex0) || (format != PSMCT16 && format != PSMCT16S))
				continue;
			const bool eight = ((tex0 >> 20) & 7) == 3;
			for (u32 k = 0; k < (eight ? 256u : 16u); k++)
				if (csa * 16 + k < 512)
					copy(csa * 16 + k, eight ? k : (csa & 15) * 16 + k);
		}
	}

	static void clut_in(GSClut& c, const State& s, const Extras& e)
	{
		for (u32 i = 0; i < 256; i++)
		{
			c.m_clut[i] = static_cast<u16>(s.clut[i]);
			c.m_clut[i + 256] = static_cast<u16>(s.clut[i] >> 16);
		}
		each_colour16(s, [&](u32 theirs, u32 ours) { c.m_clut[theirs] = static_cast<u16>(s.clut[ours]); });
		for (int i = 0; i < 2; i++)
			c.m_CBP[i] = e.clut_cbp[i];
		c.m_write.TEX0.U64 = s.ctx[(s.prim >> 9) & 1].tex0;
		c.m_write.TEXCLUT.U64 = s.texclut;
		c.m_write.next_tex0 = c.m_write.TEX0.U64;
		c.m_write.dirty = 1;
		c.m_read.dirty = true;
	}

	static void clut_out(const GSClut& c, State& s, Extras& e)
	{
		e.clut = !c.m_current_gpu_clut; // a table drawn on the graphics card is read from memory again
		for (u32 i = 0; i < 256; i++)
			s.clut[i] = c.m_clut[i] | static_cast<u32>(c.m_clut[i + 256]) << 16;
		std::fill(s.clut + 256, s.clut + 512, 0u);
		each_colour16(s, [&](u32 theirs, u32 ours) { s.clut[ours] = c.m_clut[theirs]; });
		for (int i = 0; i < 2; i++)
			e.clut_cbp[i] = c.m_CBP[i];
	}

	// The vertices that wait for the rest of their shape, as GSState::FlushPrim tells them.
	static void vertices_out(const GSState& g, State& s)
	{
		const auto& v = *g.m_vertex;
		const u32 have = v.tail - v.head, prim = s.prim & 7;
		u32 from[2] = {v.tail - 1, v.tail - 1};
		s.count = 0;
		if (!have || prim == GS_POINTLIST || prim == GS_INVALID)
			return;
		s.count = prim == GS_LINELIST || prim == GS_LINESTRIP || prim == GS_SPRITE ? 1 : static_cast<int>(std::min(have, 2u));
		if (s.count == 2)
			from[0] = prim == GS_TRIANGLEFAN ? v.head : v.tail - 2;
		for (int i = 0; i < s.count; i++)
		{
			const GSVertex& a = v.buff[from[i]];
			ps2::gs::Vertex& b = s.queue[i];
			b.x = a.XYZ.X;
			b.y = a.XYZ.Y;
			b.z = a.XYZ.Z;
			b.r = a.RGBAQ.R;
			b.g = a.RGBAQ.G;
			b.b = a.RGBAQ.B;
			b.a = a.RGBAQ.A;
			b.q = a.RGBAQ.Q;
			b.s = a.ST.S;
			b.t = a.ST.T;
			b.u = a.U & 0x3FFF;
			b.v = a.V & 0x3FFF;
			b.f = static_cast<u8>(a.FOG);
		}
	}

	// In as a packet of its own: too few for a shape, so nothing is drawn. TEX0 first (loading no colours): it works out MIPTBP1 (TEX1.MTBA).
	static void vertices_in(GSState& g, const State& s)
	{
		alignas(16) u64 p[32][2];
		u32 n = 1;
		const auto put = [&](u64 reg, u64 value) { p[n][0] = value, p[n++][1] = reg; };
		const auto bits = [](float f) { return static_cast<u64>(std::bit_cast<u32>(f)); };
		for (u32 i = 0; i < 2; i++)
			put(6 + i, s.ctx[i].tex0 & ~(7ull << 61));
		for (int i = 0; i < std::min(s.count, 2); i++)
		{
			const ps2::gs::Vertex& v = s.queue[i];
			put(0x0A, static_cast<u64>(v.f) << 56);
			put(0x01, v.r | v.g << 8 | v.b << 16 | static_cast<u64>(v.a) << 24 | bits(v.q) << 32);
			put(0x02, bits(v.s) | bits(v.t) << 32);
			put(0x03, v.u | v.v << 16);
			put(0x05, (v.x & 0xFFFF) | (v.y & 0xFFFF) << 16 | static_cast<u64>(v.z) << 32);
		}
		if (s.count)
		{
			put(0x0A, s.fog);
			put(0x01, s.rgbaq);
			put(0x02, s.st);
			put(0x03, s.uv);
		}
		p[0][0] = (n - 1) | 1u << 15 | 1ull << 60;
		p[0][1] = 0xE;
		const GIFPath path = g.m_path[0];
		const float q = g.m_q;
		g.m_path[0] = {};
		g.Transfer<0>(reinterpret_cast<const u8*>(p), n);
		g.m_path[0] = path;
		g.m_q = q;
	}

	static int bits_of(bool up, GIFRegBITBLTBUF b) { return GSLocalMemory::m_psm[up ? b.DPSM : b.SPSM].trbpp; }

	static void transfer_out(const GSState& g, Extras& e)
	{
		const auto& t = g.m_tr;
		e.transfer = g.m_env.TRXDIR.XDIR < 2 && t.w > 0 && t.h > 0 && !(t.total && t.end >= t.total);
		e.x = e.y = e.part_bytes = 0;
		if (!e.transfer || !t.total)
			return;
		const int bits = bits_of(t.write, t.m_blit);
		const s64 moved = static_cast<s64>(t.end) * 8;
		const s64 pixels = t.write ? moved / bits : (moved + bits - 1) / bits;
		e.x = static_cast<u32>(pixels % t.w);
		e.y = static_cast<u32>(pixels / t.w);
		if (bits != 24)
			return;
		e.part_bytes = static_cast<u32>(t.write ? t.end - pixels * 3 : pixels * 3 - t.end);
		const u8* pixel = t.buff + (t.write ? pixels : pixels - 1) * 3;
		for (u32 i = 0; i < (t.write ? e.part_bytes : 3u) && e.part_bytes; i++)
			e.part[i] = pixel[i];
	}

	static void transfer_in(GSState& g, const Extras& e)
	{
		auto& t = g.m_tr;
		if (!e.transfer || !(e.x || e.y || e.part_bytes) || g.m_env.TRXDIR.XDIR > 1)
			return;
		const int bits = bits_of(t.write, t.m_blit);
		const s64 pixels = static_cast<s64>(e.y) * t.w + e.x;
		const int whole = static_cast<int>(pixels * bits / 8);
		if (t.write)
		{
			int len = 16;
			t.Update(t.w, t.h, bits, len); // sets the size
			t.start = std::min(whole, t.total);
			t.end = std::min<int>(whole + static_cast<int>(e.part_bytes), t.total);
			std::copy_n(e.part, t.end - t.start, t.buff + t.start);
			t.x += static_cast<int>(e.x);
			t.y += static_cast<int>(e.y);
			return;
		}
		alignas(16) u8 none[16];
		g.InitReadFIFO(none, 16); // the whole rectangle is read at once, then handed out in pieces
		t.end = std::clamp(whole - static_cast<int>(e.part_bytes), 0, t.total);
	}
};

#include "gs/pcsx2/strips.hpp"
#include "gs/pcsx2/look.hpp"

namespace ps2::gs::pcsx2 {

namespace {

// The renderer's view of the privileged registers: what the last vertical blank in the queue brought, not what the game has written since.
alignas(64) u8 g_registers[0x2000];
u64 g_reads = 0;
double g_chip_ms = 0.0, g_chip_told = 0.0;
bool g_windowed = false;
Pcsx2Config::GSOptions g_plain; // the settings without the fixes for this game: some count only above 1x, so a new scale starts from here
FixSettings g_fixes;

void set_fixes(Pcsx2Config::GSOptions& gs)
{
	const std::string log = apply_fixes(gs, g_fixes);
	for (std::size_t at = 0; at < log.size();)
	{
		const std::size_t end = log.find('\n', at);
		std::fprintf(stderr, "[gs] %.*s\n", static_cast<int>(end - at), log.c_str() + at);
		at = end + 1;
	}
}

// The graphics device is lost: the runner changes to its own renderer, at the place where the F1 menu's switch would.
void (*g_tell_lost)(const char* why, void (*stays)(const char* why)) = nullptr;

void on_loss(const char* why)
{
	const GSVector2i size(g_gs_device ? g_gs_device->GetWindowWidth() : 0, g_gs_device ? g_gs_device->GetWindowHeight() : 0);
	std::fprintf(stderr, "[gs] %s's renderer lost the graphics device (%s) after %llu draws, window %dx%d, %gx\n", "pcsx2", why,
		static_cast<unsigned long long>(GSState::s_n), size.x, size.y, static_cast<double>(GSConfig.UpscaleMultiplier));
	g_tell_lost(why, refuse_loss);
}

// The depth copies and the read-back buffers belong to the device that goes; kept, they would be used on the next one.
void on_closing();

// The folder of the texture pack, or nothing: not set, "0", or not there.
std::string pack_folder()
{
	std::string pack;
#ifdef _WIN32
	if (const wchar_t* value = _wgetenv(L"PS2_TEX_PACK"))
		pack = StringUtil::WideStringToUTF8String(value);
#else
	if (const char* value = std::getenv("PS2_TEX_PACK"))
		pack = value;
#endif
	if (pack.empty() || pack == "0")
		return {};
	pack = Path::RealPath(pack);
	if (!FileSystem::DirectoryExists(pack.c_str()))
	{
		std::fprintf(stderr, "[gs] texture pack: the folder is not there\n");
		return {};
	}
	return pack;
}

// The pack on or off while the game runs. The rest stays as it is, the resolution chosen in the menu included.
void switch_pack(bool on)
{
	g_plain.LoadTextureReplacements = on;
	Pcsx2Config::GSOptions next = g_plain;
	next.UpscaleMultiplier = GSConfig.UpscaleMultiplier;
	set_fixes(next);
	next.Renderer = GSConfig.Renderer;
	next.DisableShaderCache = GSConfig.DisableShaderCache;
	next.TexturePreloading = std::min(next.TexturePreloading, GSConfig.TexturePreloading);
	EmuConfig.GS = next;
	GSUpdateConfig(next);
}

// PS2_GS_STRIPS=0: every register through PCSX2's own handlers, as before (strips.hpp).
bool g_own_strips = [] {
	const char* e = std::getenv("PS2_GS_STRIPS");
	return !e || std::strcmp(e, "0") != 0;
}();

#ifdef _WIN32
void open_chip_clock();
#endif

bool open(const BackendOptions& options)
{
	next_loss_run();
	g_tell_lost = options.lost;
	set_loss_calls(options.lost ? on_loss : nullptr, on_closing);
	EmuConfig.GS.UpscaleMultiplier = options.scale;
	EmuConfig.GS.AspectRatio = options.widescreen ? AspectRatioType::R16_9 : AspectRatioType::R4_3;
	EmuConfig.CurrentAspectRatio = EmuConfig.GS.AspectRatio; // the one the present reads
	// PS2_GS_ADAPTER=<name>, for tests: that graphics chip instead of the first one, "Microsoft Basic Render Driver" for Windows' software one
	if (const char* adapter = std::getenv("PS2_GS_ADAPTER"))
		EmuConfig.GS.Adapter = adapter;
	EmuConfig.GS.FXAA = false;
	// PS2_NO_DEINTERLACE (as for the other renderers): each field as it is, without the half-height field's offset of one line on
	// alternate fields. A game patched to draw every field at the same place (a progressive or 60 fps patch) would otherwise jump by a
	// line from one picture to the next. PS2_GS_FIXES "deinterlace=n" still sets another mode.
	if (std::getenv("PS2_NO_DEINTERLACE"))
		EmuConfig.GS.InterlaceMode = GSInterlaceMode::Off;
	// The texture pack (PS2_TEX_PACK): PCSX2's loader reads the chosen folder itself. It is opened switched on, so that what it finds is known.
	const std::string pack = pack_folder();
	GSTextureReplacements::SetExplicitDirectory(pack);
	EmuConfig.GS.LoadTextureReplacements = !pack.empty();
	ps2::set_tex_pack_loaded(false);
	// the fixes for this game: PCSX2's list (PS2_GS_LIST=0 leaves it out), then what the player sets
	const char* list = std::getenv("PS2_GS_LIST");
	g_fixes = {VMManager::GetDiscSerial(), !list || std::strcmp(list, "0") != 0, options.blending, options.fixes};
	g_plain = EmuConfig.GS;
	set_fixes(EmuConfig.GS);
	if (!options.cache_folder.empty())
		set_cache_folder(options.cache_folder);
	if (!ps2_pcsx2_gs_open(options.api.c_str(), g_registers))
		return false;
	PS2GSStateAccess::Extent::install(*g_gs_renderer, g_own_strips);
	if (!pack.empty())
	{
		const u32 files = GSTextureReplacements::GetReplacementFileCount();
		const std::string shown(Path::GetFileName(pack)); // the last folder only: a path can hold the player's name, and this log goes into reports
		if (files)
			std::fprintf(stderr, "[gs] texture pack: %u replacements in %s\n", files, shown.c_str());
		else
			std::fprintf(stderr, "[gs] texture pack: no .dds or .png replacements in %s\n", shown.c_str());
		ps2::set_tex_pack_loaded(files != 0);
		if (!files || !ps2::tex_pack_on()) // nothing to draw, or switched off in the menu before this renderer took over
			switch_pack(false);
	}
	if ((options.stats || g_windowed) && !g_gs_device->SetGPUTimingEnabled(true)) // the window's title shows it
		std::fprintf(stderr, "[gs] this renderer cannot measure the graphics chip's time\n");
#ifdef _WIN32
	open_chip_clock();
#endif
	return true;
}

struct alignas(16) Quad
{
	u64 half[2];
};

// Path 1 goes to the fourth reader, the one without PCSX2's special rules for VU1 memory (it stops at the first EOP and drops a packet
// that a message does not end): our messages hold exactly what was kicked, and a packet that wraps round VU1's memory comes in two.
constexpr int kReader[4] = {3, 3, 1, 2};

// PS2_GS_GUARD=1, for tests: every message is read from the end of a buffer with a page behind it that nobody may
// read, so a read past the message's end stops the program at once, and not only where no memory happens to follow. At the end it says how
// many messages ended inside a loop of a PACKED tag, and how many of those in the tag's last loop.
struct Guard
{
	static constexpr std::size_t kPage = 0x10000;
	static bool on()
	{
		static const bool set = std::getenv("PS2_GS_GUARD") != nullptr;
		return set;
	}
	u8* memory = nullptr;
	std::size_t room = 0;
	u64 messages[4] = {}, cut[4] = {}, cut_last[4] = {};

	const u8* at_the_end(const u8* data, std::size_t bytes)
	{
		if (bytes > room) // a smaller buffer from before stays as it is
		{
			room = std::max<std::size_t>(std::bit_ceil(bytes), 1 << 22);
			memory = static_cast<u8*>(_aligned_malloc(room + kPage, kPage));
#ifdef _WIN32
			DWORD before;
			const bool shut = VirtualProtect(memory + room, kPage, PAGE_NOACCESS, &before);
#else
			const bool shut = mprotect(memory + room, kPage, PROT_NONE) == 0;
#endif
			if (!shut)
				std::fprintf(stderr, "[gs] guard: this system does not close the page\n");
		}
		return static_cast<const u8*>(std::memcpy(memory + room - bytes, data, bytes));
	}

	void count(int path)
	{
		const GIFPath& p = g_gs_renderer->m_path[kReader[path]];
		const bool inside = p.nloop && p.tag.FLG == GIF_FLG_PACKED && p.reg;
		messages[path]++;
		cut[path] += inside;
		cut_last[path] += inside && p.nloop == 1;
	}

	void tell() const
	{
		for (int i = 1; on() && i < 4; i++)
			std::fprintf(stderr, "[gs] guard: path %d: %llu messages, %llu ended inside a loop, %llu of them the last one\n", i,
				static_cast<unsigned long long>(messages[i]), static_cast<unsigned long long>(cut[i]), static_cast<unsigned long long>(cut_last[i]));
	}
};
Guard g_guard;

void transfer(int path, const std::uint8_t* data, std::uint32_t qwc)
{
	if (dead())
		return;
	if (Guard::on()) [[unlikely]]
		data = g_guard.at_the_end(data, static_cast<std::size_t>(qwc) * 16);
	// PCSX2 reads quadwords with aligned loads; VIF1's DIRECT data can start in the middle of one
	if (reinterpret_cast<std::uintptr_t>(data) & 15)
	{
		static std::vector<Quad> aligned;
		if (aligned.size() < qwc)
			aligned.resize(qwc);
		std::memcpy(aligned.data(), data, static_cast<std::size_t>(qwc) * 16);
		data = reinterpret_cast<const std::uint8_t*>(aligned.data());
	}
	if (g_own_strips)
		switch (path)
		{
			case 2: PS2GSStateAccess::Strips::transfer<1>(*g_gs_renderer, data, qwc); break;
			case 3: PS2GSStateAccess::Strips::transfer<2>(*g_gs_renderer, data, qwc); break;
			default: PS2GSStateAccess::Strips::transfer<3>(*g_gs_renderer, data, qwc); break;
		}
	else switch (path)
	{
		case 2: g_gs_renderer->Transfer<1>(data, qwc); break;
		case 3: g_gs_renderer->Transfer<2>(data, qwc); break;
		default: g_gs_renderer->Transfer<3>(data, qwc); break;
	}
	if (Guard::on()) [[unlikely]]
		g_guard.count(path & 3);
}

void end_packet(int path)
{
	if (!dead())
		g_gs_renderer->m_path[kReader[path & 3]].nloop = 0;
}

// The GIF forgets its packets; the GS and an image transfer it has under way are not touched (GSgifSoftReset would end the transfer too).
void gif_reset()
{
	if (dead())
		return;
	for (GIFPath& path : g_gs_renderer->m_path)
		path = {};
}

void reset(bool power_on)
{
	if (dead())
		return;
	GSreset(power_on);
	if (power_on)
		std::memset(g_gs_renderer->m_mem.m_vm8, 0, GSLocalMemory::m_vmsize);
}

void vsync(const PrivRegs& regs)
{
	if (dead())
		return;
	// 15 registers, 16 bytes apart from 0x12000000, in the struct's order
	const std::uint64_t* from = &regs.pmode;
	for (int i = 0; i < 15; i++)
		std::memcpy(g_registers + i * 16, from + i, 8);
	// CSR as PCSX2's core has it at this call: FIELD still the old one, the other of the field handed over (its MTGS.cpp)
	const std::uint64_t csr = regs.field ? 0 : 0x2000;
	std::memcpy(g_registers + 0x1000, &csr, 8);
	count_vsync();
	GSvsync(static_cast<u32>(regs.field), true);
}

void read_image(std::uint8_t* data, std::uint32_t qwords)
{
	std::memset(data, 0, static_cast<std::size_t>(qwords) * 16);
	if (dead())
		return;
	GSInitAndReadFIFO(data, qwords);
	g_reads++;
}

TripCopy g_trips[4];

void on_closing()
{
	look_free();
	for (TripCopy& c : g_trips)
		PS2GSStateAccess::trip_free(c);
	if (g_texture_cache)
		PS2GSStateAccess::downloads_free(*g_texture_cache);
}

bool trip_save(std::uint32_t slot, std::uint64_t buf, std::uint64_t pos, std::uint64_t reg, std::uint32_t bytes)
{
	if (dead())
		return false;
	return PS2GSStateAccess::trip_save(*g_gs_renderer, g_trips[slot & 3], GIFRegBITBLTBUF{buf}, GIFRegTRXPOS{pos}, GIFRegTRXREG{reg}, bytes);
}

bool trip_restore(std::uint32_t slot, int path, std::uint32_t qwc)
{
	if (dead())
		return false;
	return PS2GSStateAccess::trip_restore(*g_gs_renderer, g_trips[slot & 3], g_gs_renderer->m_path[kReader[path & 3]], qwc);
}

bool trip_read(std::uint32_t slot, std::uint8_t* data, std::uint32_t bytes)
{
	if (dead())
		return false;
	g_reads++;
	return PS2GSStateAccess::trip_read(g_trips[slot & 3], data, bytes);
}

void transfer_registers(std::uint64_t& buf, std::uint64_t& pos, std::uint64_t& reg)
{
	buf = g_gs_renderer->m_env.BITBLTBUF.U64;
	pos = g_gs_renderer->m_env.TRXPOS.U64;
	reg = g_gs_renderer->m_env.TRXREG.U64;
}

bool picture(std::vector<std::uint32_t>& rgba, std::uint32_t& width, std::uint32_t& height)
{
	if (dead() || !(g_registers[0] & 3)) // both display circuits are off
		return false;
	std::vector<u32> pixels;
	u32 w = 0, h = 0;
	if (!GSSaveSnapshotToMemory(0, 0, false, true, &w, &h, &pixels) || !w || !h)
		return false;
	rgba.assign(pixels.begin(), pixels.end());
	for (std::uint32_t& p : rgba)
		p |= 0xFF000000u;
	width = w;
	height = h;
	return true;
}

bool attach(int kind, void* display, std::uint64_t window, void* surface, std::uint32_t width, std::uint32_t height)
{
	// WindowTarget::Kind (ps2/system.hpp): X11, Wayland, Canvas, Win32, Metal
	g_windowed = kind == 0 || kind == 1 || kind == 3;
	switch (kind)
	{
		case 0: set_window(Window::x11, display, reinterpret_cast<void*>(static_cast<std::uintptr_t>(window)), width, height); return true;
		case 1: set_window(Window::wayland, display, surface, width, height); return true;
		case 3: set_window(Window::win32, nullptr, surface, width, height); return true;
		default: return false;
	}
}

void resize_window(std::uint32_t width, std::uint32_t height) 
{
	if (!dead())
		GSResizeDisplayWindow(width, height, 1.0f);
}

void present_again()
{
	if (dead())
		return;
	if (ps2::tex_pack_loaded() && ps2::tex_pack_on() != g_plain.LoadTextureReplacements)
		switch_pack(ps2::tex_pack_on());
	GSPresentCurrentFrame();
}

constexpr std::uint32_t kMaxScale = 8;

std::uint32_t set_scale(std::uint32_t scale)
{
	if (dead())
		return static_cast<std::uint32_t>(GSConfig.UpscaleMultiplier);
	Pcsx2Config::GSOptions next = g_plain;
	next.UpscaleMultiplier = static_cast<float>(scale);
	set_fixes(next);
	// what the open settled, and what the renderer turned down by itself: as it is, or the whole device would start anew
	next.Renderer = GSConfig.Renderer;
	next.DisableShaderCache = GSConfig.DisableShaderCache;
	next.TexturePreloading = std::min(next.TexturePreloading, GSConfig.TexturePreloading);
	EmuConfig.GS = next;
	GSUpdateConfig(next);
	return static_cast<std::uint32_t>(GSConfig.UpscaleMultiplier);
}

void set_widescreen(bool wide)
{
	const AspectRatioType now = wide ? AspectRatioType::R16_9 : AspectRatioType::R4_3;
	if (EmuConfig.CurrentAspectRatio == now)
		return;
	g_plain.AspectRatio = EmuConfig.GS.AspectRatio = GSConfig.AspectRatio = now;
	EmuConfig.CurrentAspectRatio = now; // the one the present reads
}

// Reading a small copy of the shown picture waits for all the chip was given before it.
void wait_idle()
{
	if (dead())
		return;
	g_gs_renderer->Flush(GSState::VSYNC);
	std::vector<u32> pixels;
	u32 w = 0, h = 0;
	GSSaveSnapshotToMemory(16, 16, false, true, &w, &h, &pixels);
}

// GSState::Freeze's layout, version 9, filled from or read into our own state. Two directions, one list.
struct Blob
{
	u8* at;
	bool saving; // from the blob into our state
	template <typename T>
	void field(T& value)
	{
		if (saving)
			std::memcpy(&value, at, sizeof value);
		else
			std::memcpy(at, &value, sizeof value);
		at += sizeof value;
	}
	void bytes(u8* data, std::size_t size)
	{
		if (saving)
			std::memcpy(data, at, size);
		else
			std::memcpy(at, data, size);
		at += size;
	}
};

struct Extra
{
	u64 prim = 0, trxdir = 0;
	u32 paths[4][5] = {};
};

constexpr u32 kVersion = 9;

void walk_state(Blob& b, State& s, u8* memory, Extra& x)
{
	u32 version = kVersion;
	b.field(version);
	b.field(x.prim);
	b.field(s.prmodecont);
	b.field(s.texclut);
	b.field(s.scanmsk);
	b.field(s.texa);
	b.field(s.fogcol);
	b.field(s.dimx);
	b.field(s.dthe);
	b.field(s.colclamp);
	b.field(s.pabe);
	b.field(s.bitbltbuf);
	b.field(x.trxdir);
	b.field(s.trxpos);
	b.field(s.trxreg);
	b.field(s.trxreg);
	for (Context& c : s.ctx)
	{
		b.field(c.xyoffset);
		b.field(c.tex0);
		b.field(c.tex1);
		b.field(c.clamp);
		b.field(c.miptbp1);
		b.field(c.miptbp2);
		b.field(c.scissor);
		b.field(c.alpha);
		b.field(c.test);
		b.field(c.fba);
		b.field(c.frame);
		b.field(c.zbuf);
	}
	b.field(s.rgbaq);
	b.field(s.st);
	u32 uv = static_cast<u32>(s.uv), fog = static_cast<u32>(s.fog >> 56);
	b.field(uv);
	b.field(fog);
	s.uv = uv;
	s.fog = static_cast<u64>(fog) << 56;
	u64 none = 0;
	b.field(none); // the last vertex's position
	b.field(none);
	// The image transfer: as one that has not moved anything yet; transfer_in then puts it where it was.
	const bool up = (x.trxdir & 3) == 0;
	const int shift = up ? 32 : 0;
	int x0 = static_cast<int>(s.trxpos >> shift) & 0x7FF, y0 = static_cast<int>(s.trxpos >> (shift + 16)) & 0x7FF;
	int w = static_cast<int>(s.trxreg) & 0xFFF, h = static_cast<int>(s.trxreg >> 32) & 0xFFF;
	int rect[4] = {x0, y0, x0 + w, y0 + h}, zero = 0;
	bool write = up;
	u64 buf = s.bitbltbuf, pos = s.trxpos, reg = s.trxreg;
	b.field(x0);
	b.field(y0);
	b.field(w);
	b.field(h);
	b.field(buf);
	b.field(pos);
	b.field(reg);
	b.field(rect);
	b.field(zero);
	b.field(zero);
	b.field(zero);
	b.field(write);
	b.bytes(memory, kMemorySize);
	for (auto& path : x.paths)
		b.field(path);
	b.field(s.q);
}

void load(const State& state, const std::uint8_t* memory, const Extras& extras)
{
	State s = state;
	Extra x;
	// PRMODE's bits count while PRMODECONT.AC is 0; the renderer keeps the mix of both in one register
	x.prim = (s.prmodecont & 1) ? s.prim : (s.prim & 7) | (s.prmode & ~7ull);
	x.trxdir = extras.transfer && (s.trxdir & 3) < 2 ? s.trxdir & 3 : 3;
	// without a colour table of its own the renderer reads the one of the texture in use from memory again, if its TEX0 asks for one
	for (Context& c : s.ctx)
		c.tex0 = (c.tex0 & ~(7ull << 61)) | (extras.clut ? 0 : 1ull << 61);
	freezeData data = {};
	if (GSfreeze(FreezeAction::Size, &data) != 0 || data.size <= static_cast<int>(kMemorySize))
		return;
	std::vector<u8> bytes(static_cast<std::size_t>(data.size) + 64);
	data.data = bytes.data();
	Blob b{bytes.data(), false};
	walk_state(b, s, const_cast<u8*>(memory), x);
	if (b.at - bytes.data() != data.size)
	{
		std::fprintf(stderr, "[gs] the renderer's state has another layout (%d bytes, ours %d): nothing loaded\n", data.size, static_cast<int>(b.at - bytes.data()));
		return;
	}
	if (GSfreeze(FreezeAction::Load, &data) != 0)
	{
		std::fprintf(stderr, "[gs] the renderer did not take the state\n");
		return;
	}
	s.prim = x.prim;
	if (extras.clut)
		PS2GSStateAccess::clut_in(g_gs_renderer->m_mem.m_clut, s, extras);
	PS2GSStateAccess::transfer_in(*g_gs_renderer, extras);
	PS2GSStateAccess::vertices_in(*g_gs_renderer, s);
}

bool save(State& state, std::uint8_t* memory, Extras& extras)
{
	freezeData data = {};
	if (GSfreeze(FreezeAction::Size, &data) != 0)
		return false;
	std::vector<u8> bytes(static_cast<std::size_t>(data.size) + 64);
	data.data = bytes.data();
	// what it has drawn lies in the graphics card: into local memory first
	const bool read_back = GSConfig.UserHacks_ReadTCOnClose;
	GSConfig.UserHacks_ReadTCOnClose = !dead();
	if (dead())
		PS2GSStateAccess::forget_waiting(*g_gs_renderer);
	const bool ok = GSfreeze(FreezeAction::Save, &data) == 0;
	GSConfig.UserHacks_ReadTCOnClose = read_back;
	if (!ok)
		return false;
	Extra x;
	Blob b{bytes.data(), true};
	walk_state(b, state, memory, x);
	state.prim = state.prmode = x.prim;
	state.trxdir = x.trxdir;
	PS2GSStateAccess::vertices_out(*g_gs_renderer, state);
	PS2GSStateAccess::clut_out(g_gs_renderer->m_mem.m_clut, state, extras);
	PS2GSStateAccess::transfer_out(*g_gs_renderer, extras);
	return true;
}

void load_paths(const PathState (&paths)[4])
{
	for (int i = 1; i < 4; i++)
	{
		GIFPath& to = g_gs_renderer->m_path[kReader[i]];
		alignas(16) u64 tag[2] = {paths[i].tag[0], paths[i].tag[1]};
		to.SetTag(tag);
		to.reg = 0;
		if (to.nloop) // SetTag turns some tags of 9 and 12 registers into three or four times as many loops of 3
		{
			to.nloop -= paths[i].reg / to.nreg;
			to.reg = paths[i].reg % to.nreg;
		}
	}
}

#ifdef _WIN32
// How long Windows says the chip worked for this program, in ms (the number the Task Manager shows), or below 0 when Windows does not say. Direct3D 11
// only: it hands the chip its commands bit by bit while the program is still working out the picture, so the time from the first to the last command of
// a picture, which PCSX2 measures, is mostly waiting when the program is the slow part (Metal Gear Solid 3's jungle: 15 ms and 99 % shown, 3 ms of work).
// On Direct3D 12 PCSX2's number was right in the same scene (2 to 3 ms, slow and fast), so it stays there and on Vulkan, which was not compared.
struct ChipClock
{
	// D3DKMT_QUERYSTATISTICS of d3dkmthk.h (Windows' driver kit, not in our compiler's headers), 64 bit
	struct Query
	{
		u32 type;
		LUID adapter;
		HANDLE process;
		union
		{
			u64 running_time; // of one engine for one program, in 100 ns
			u32 adapter_info[2]; // memory segments, engines
			u8 room[776];
		};
		u32 node, pad;
	};
	static_assert(sizeof(Query) == 808 && offsetof(Query, process) == 16 && offsetof(Query, node) == 800);
	enum : u32
	{
		Adapter = 0,
		ProcessNode = 6
	};
	using Function = LONG(WINAPI*)(const Query*);
	Function ask = nullptr;
	LUID adapter = {};
	u32 nodes = 0;
	double base = 0.0, last = 0.0;

	double sum() const
	{
		double ms = 0.0;
		for (u32 i = 0; i < nodes; i++)
		{
			Query q = {};
			q.type = ProcessNode, q.adapter = adapter, q.process = GetCurrentProcess(), q.node = i;
			if (ask(&q) >= 0)
				ms += static_cast<double>(q.running_time) / 1e4;
		}
		return ms;
	}

	void open()
	{
		*this = {};
		if (g_gs_device->GetRenderAPI() != RenderAPI::D3D11)
			return;
		wil::com_ptr_nothrow<IDXGIDevice> device;
		wil::com_ptr_nothrow<IDXGIAdapter> chip;
		DXGI_ADAPTER_DESC desc = {};
		if (FAILED(static_cast<GSDevice11*>(g_gs_device.get())->GetD3DDevice()->QueryInterface(IID_PPV_ARGS(device.put()))) || FAILED(device->GetAdapter(chip.put())) ||
			FAILED(chip->GetDesc(&desc)))
			return;
		ask = reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"gdi32.dll"), "D3DKMTQueryStatistics")));
		Query q = {};
		q.type = Adapter, q.adapter = adapter = desc.AdapterLuid;
		if (ask && ask(&q) >= 0 && q.adapter_info[1] <= 64)
			nodes = q.adapter_info[1];
		last = g_chip_ms; // goes on from what an earlier start of the renderer counted
		base = nodes ? sum() - last : 0.0;
	}

	double ms()
	{
		if (!nodes)
			return -1.0;
		return last = std::max(last, sum() - base);
	}
};
ChipClock g_chip_clock;

void open_chip_clock()
{
	g_chip_clock.open();
}
#endif

double busy_ms()
{
	if (dead())
		return g_chip_ms;
#ifdef _WIN32
	if (const double ms = g_chip_clock.ms(); ms >= 0.0)
		return g_chip_ms = ms;
#endif
	g_chip_ms += g_gs_device->GetAndResetAccumulatedGPUTime() + PerformanceMetrics::g_presented_gpu_ms;
	PerformanceMetrics::g_presented_gpu_ms = 0.0;
	return g_chip_ms;
}

BackendStats stats()
{
	BackendStats s;
#ifdef _WIN32
	if (g_chip_clock.nodes && !dead())
	{
		// Asking Windows takes about 0.05 ms, too much for every refresh of a speed measurement: once a second, and until then the mean of the second before.
		static u64 asked = 0;
		static u32 refreshes = 0;
		static double mean = 0.0;
		refreshes++;
		if (const u64 now = GetTickCount64(); now - asked >= 1000)
		{
			mean = (busy_ms() - g_chip_told) / refreshes;
			g_chip_told = g_chip_ms;
			asked = now, refreshes = 0;
		}
		s.chip_ms = mean;
	}
	else
#endif
	{
		s.chip_ms = busy_ms() - g_chip_told;
		g_chip_told = g_chip_ms;
	}
	s.draws = GSState::s_n;
	s.reads = g_reads;
	return s;
}

void close()
{
	g_guard.tell();
	GSclose(); // on_closing first
}

} // namespace

void use_strips(bool own)
{
	g_own_strips = own;
	if (g_gs_renderer)
		PS2GSStateAccess::Extent::install(*g_gs_renderer, own);
}

std::uint64_t queue_sum()
{
	static u32 vertex = 0, index = 0;
	return g_gs_renderer ? PS2GSStateAccess::Sum::add(*g_gs_renderer, 0, vertex, index) : 0;
}

std::uint64_t own_vertices() { return PS2GSStateAccess::Strips::taken; }

// A plain constant, read before the processor is known to have it.
#ifdef __SSE4_1__
extern const bool kNeedsSse41 = true;
#else
extern const bool kNeedsSse41 = false;
#endif

const Backend& backend()
{
	static const Backend b = {"pcsx2", open, transfer, end_packet, gif_reset, reset, vsync, read_image, trip_save, trip_restore, trip_read, transfer_registers, picture, attach, resize_window,
		present_again, set_panel, kMaxScale, set_scale, set_widescreen, wait_idle, load, save, load_paths, stats, busy_ms, look_sharpens, close};
	return b;
}

} // namespace ps2::gs::pcsx2

bool ps2_gs_leave_out() { return ps2::gs::g_leave_out.load(std::memory_order_relaxed); } // asked by GSRenderer::VSync
