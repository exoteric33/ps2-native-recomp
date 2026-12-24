// Part of ps2-native-recomp, GPL-3.0-or-later. The vertex steps follow PCSX2's GSState.cpp and GSVertexTraceFMM.cpp (GPL-3.0+).
// Triangle strips straight into PCSX2's vertex queue. PCSX2 takes a PACKED tag a register at a time: a call through a
// pointer for each one, and at each vertex it loads and stores the whole state of the queue, looks up settings that cannot change inside a tag and
// asks whether the draw reads its own target. Most of what a game's vector unit sends is one long strip per tag, so here the tag is looked at once
// and its vertices go through one loop that keeps the state in registers. Everything that is not the plain case goes to PCSX2's own handlers, a
// loop of the tag at a time, so what they do about a new draw stays in one place:
//   - a register changed since the last draw's vertices: until the handlers have looked at it (GSState::CheckFlushes);
//   - the first triangle of a draw (it takes the copy of the registers the draw goes by);
//   - a vertex that makes the queue grow or fills it.
// The queue, the indices, the last positions and the draw's rectangle are the same bits as after PCSX2's handlers: ps2pcsx2wiretest <api> strips.
#pragma once

struct PS2GSStateAccess::Strips
{
	static inline u64 taken = 0; // vertices, for the test
	// Where a loop of the tag has its registers, in bytes. The position is the last one of the loop.
	struct Shape
	{
		u32 step = 0, st = 0, rgba = 0;
		bool has_st = false, has_rgba = false, fog = false, whole = false; // whole: PCSX2 has a handler for the loop as one
	};

	static bool shape_of(const GIFPath& p, Shape& s)
	{
		s.step = p.nreg * 16;
		for (u32 i = 0; i + 1 < p.nreg; i++)
		{
			switch (p.regs.U8[i])
			{
				case GIF_REG_STQ:
					if (s.has_st || s.has_rgba) // a colour takes the Q that came before it
						return false;
					s.has_st = true, s.st = i * 16;
					break;
				case GIF_REG_RGBA:
					if (s.has_rgba)
						return false;
					s.has_rgba = true, s.rgba = i * 16;
					break;
				case GIF_REG_NOP: break;
				default: return false;
			}
		}
		const u32 last = p.regs.U8[p.nreg - 1];
		s.fog = last == GIF_REG_XYZF2;
		s.whole = p.type == GIFPath::TYPE_STQRGBAXYZ2 || p.type == GIFPath::TYPE_STQRGBAXYZF2;
		return s.fog || last == GIF_REG_XYZ2;
	}

	// Nothing here can change inside a tag that only holds vertices.
	static bool plain(GSState& g)
	{
		const GIFRegPRIM& prim = *g.PRIM;
		if (prim.PRIM != GS_TRIANGLESTRIP || prim.AA1 || g.m_scissor_invalid || GSConfig.UserHacks_DrawBuffering ||
			GSConfig.UserHacks_Limit24BitDepth != GSLimit24BitDepth::Disabled)
			return false;
		if (prim.TME) // a texture that starts where the draw's target does: IsAutoFlushDraw may split the draw
		{
			const GSDrawingContext& c = *g.m_context;
			const u32 frame = c.FRAME.Block(), depth = c.ZBUF.Block();
			for (u32 level = 0; level <= std::min<u32>(c.TEX1.MXL, 6); level++) // GetTex0Layer reports a 7 as an error and takes level 0
				if (const u32 at = g.GetTex0Layer(level).TBP0; at == frame || at == depth)
					return false;
		}
		return true;
	}

	static void one(GSState& g, const GIFPath& p, const Shape& s, const u8* mem)
	{
		const GIFPackedReg* r = reinterpret_cast<const GIFPackedReg*>(mem);
		if (s.whole)
			(g.*g.m_fpGIFPackedRegHandlersC[s.fog ? GIF_REG_STQRGBAXYZF2 : GIF_REG_STQRGBAXYZ2])(r, 3);
		else
			for (u32 i = 0; i < p.nreg; i++)
				(g.*g.m_fpGIFPackedRegHandlers[p.regs.U8[i]])(r + i);
	}

	static u64 low(const GSVector4i& v)
	{
		u64 out;
		GSVector4i::storel(&out, v);
		return out;
	}

	template <bool ST, bool RGBA, bool FOG>
	static void run(GSState& g, const GIFPath& p, const Shape& s, const u8* mem, u32 loops)
	{
		const u32 at_xyz = s.step - 16;
		const GSVector4i xyof = g.m_xyof;
		const GSVector4i cull_low = g.m_context->scissor.cull.xyxy(), cull_high = g.m_context->scissor.cull.zwzw();
		const bool native = g.m_nativeres;
		const GSVector4i one_more(0, 0, 1, 1), tiny = GSVector4i::cast(GSVector4(FLT_MIN)), zero = GSVector4i::zero();
		while (loops)
		{
			GSState::GSVertexBuff& vb = *g.m_vertex;
			GSState::GSIndexBuff& ib = *g.m_index;
			// so many vertices go in before the queue has to grow or the draw is full
			const u32 full = std::min(g.m_max_vertex_count, 0xFFFFu - 3);
			u32 tail = vb.tail;
			if ((g.m_dirty_gs_regs && ib.tail) || g.m_scissor_invalid || tail + 1 >= full)
			{
				one(g, p, s, mem);
				mem += s.step, loops--;
				continue;
			}
			u32 left = std::min(loops, full - 1 - tail);
			const u32 batch = left;
			loops -= batch;

			GSVertex* const buff = vb.buff;
			u16* index = ib.buff + ib.tail;
			const bool begun = ib.tail != 0;
			u32 head = vb.head, next = vb.next, xy_tail = vb.xy_tail;
			GSVector4i m0(g.m_v.m[0]), m1(g.m_v.m[1]);
			const GSVector4i uvf = GSVector4i::loadl(&g.m_v.UV); // UV and FOG
			GSVector4i q = GSVector4i::load(static_cast<int>(std::bit_cast<u32>(g.m_q)));
			GSVector4i a = vb.xy[(xy_tail - 2) & 3], b = vb.xy[(xy_tail - 1) & 3];
			u64 key_a = low(a), key_b = low(b);
			GSVector4i least = GSVector4i::x7fffffff(), most = GSVector4i::x80000000();
			bool drawn = false, first = false;
			do
			{
				if constexpr (ST)
				{
					const GSVector4i st = GSVector4i::load<true>(mem + s.st);
					q = st.zzzz();
					q = q.blend8(tiny, q == zero); // see GSState::GIFPackedRegHandlerSTQ
					if (!s.whole)
						q = GSVector4i::cast(GSVector4::cast(q).replace_nan(GSVector4::m_max));
					if constexpr (RGBA)
						m0 = st.upl64(GSVector4i::load<true>(mem + s.rgba).shuffle8(GSVector4i::load(0x0c080400)).upl32(q));
					else
						m0 = st.upl64(m0.zwzw());
				}
				else if constexpr (RGBA)
					m0 = m0.upl64(GSVector4i::load<true>(mem + s.rgba).shuffle8(GSVector4i::load(0x0c080400)).upl32(q));
				const GSVector4i r = GSVector4i::load<true>(mem + at_xyz);
				const GSVector4i xy16 = r.upl16(r.srl<4>());
				if constexpr (FOG)
					m1 = xy16.upl32(uvf).upl32(r.zwzw().srl32<4>() & GSVector4i::x00ffffff().upl32(GSVector4i::x000000ff()));
				else
					m1 = xy16.upl32(r.zzzz()).upl64(uvf);
				GSVector4i::store<true>(&buff[tail].m[0], m0);
				GSVector4i::store<true>(&buff[tail].m[1], m1);
				const GSVector4i c = (r.xyxy() & GSVector4i::x0000ffff()).sub32(xyof);
				const u64 key_c = low(c);
				vb.xy[xy_tail & 3] = c;
				xy_tail++, tail++;
				if (tail - head >= 3)
				{
					bool take = !(reinterpret_cast<const u32*>(mem + at_xyz)[3] & 0x8000);
					if (take)
					{
						GSVector4i box = a.min_i32(b).min_i32(c).blend32<0xc>(a.max_i32(b).max_i32(c));
						if (native)
							box = ((box + GSVector4i(0xF, 0xF, -1, -1)) & GSVector4i(~0xF)) + one_more;
						else
							box -= ((box & GSVector4i(0xF)) == zero) & one_more;
						const GSVector4i seen = (box + one_more).sat_i32(cull_low, cull_high);
						take = ((seen < seen.zwzw()) & (box < box.zwzw())).mask() == 0x00ff && key_a != key_b && key_b != key_c && key_a != key_c;
						if (take)
						{
							if (!begun) // PCSX2's handler takes this vertex again and begins the draw
							{
								xy_tail--, tail--;
								first = true;
								break;
							}
							if (next < head)
							{
								buff[next + 0] = buff[head + 0];
								buff[next + 1] = buff[head + 1];
								buff[next + 2] = buff[head + 2];
								head = next;
								tail = next + 3;
							}
							index[0] = static_cast<u16>(head + 0);
							index[1] = static_cast<u16>(head + 1);
							index[2] = static_cast<u16>(head + 2);
							index += 3;
							next = head + 3;
							least = least.min_i32(box);
							most = most.max_i32(box);
							drawn = true;
						}
					}
					head++;
				}
				a = b, b = c;
				key_a = key_b, key_b = key_c;
				mem += s.step;
			} while (--left);

			vb.head = head, vb.tail = tail, vb.next = next, vb.xy_tail = xy_tail;
			ib.tail = static_cast<u32>(index - ib.buff);
			if (drawn)
				g.temp_draw_rect = g.temp_draw_rect.runion(least.blend32<0xc>(most).sra32<4>() + one_more).rintersect(g.m_context->scissor.in);
			g.m_v.m[0] = m0;
			g.m_v.m[1] = m1;
			if constexpr (ST)
				g.m_q = std::bit_cast<float>(GSVector4i::store(q));
			loops += left;
			taken += batch - left;
			if (first)
			{
				one(g, p, s, mem);
				mem += s.step, loops--;
			}
			else if constexpr (ST)
			{
				if (s.whole) // that handler leaves the last Q as it came
					std::memcpy(&g.m_q, mem - s.step + s.st + 8, 4);
			}
		}
	}

	template <bool ST, bool RGBA>
	static void run_fog(GSState& g, const GIFPath& p, const Shape& s, const u8* mem)
	{
		s.fog ? run<ST, RGBA, true>(g, p, s, mem, p.nloop) : run<ST, RGBA, false>(g, p, s, mem, p.nloop);
	}

	// A message, in place of GSState::Transfer.
	template <int index>
	static void transfer(GSState& g, const u8* mem, u32 size)
	{
		GIFPath& p = g.m_path[index];
		const u8* from = mem; // what waits for PCSX2's own reader
		if (!p.nloop && !g.m_dump) // a recording takes messages as they come
		{
			while (size)
			{
				GIFTag tag;
				std::memcpy(&tag, mem, 16);
				const u32 loops = tag.NLOOP, regs = tag.NREG ? tag.NREG : 16;
				const u32 data = !loops ? 0 : tag.FLG == GIF_FLG_PACKED ? loops * regs : tag.FLG == GIF_FLG_REGLIST ? (loops * regs + 1) / 2 : loops;
				if (data >= size) // the message ends inside this tag
					break;
				if (loops >= 4 && tag.FLG == GIF_FLG_PACKED && regs <= 4 && take(g, p, tag, from, mem, index))
					from = mem + (data + 1) * 16;
				mem += (data + 1) * 16;
				size -= data + 1;
			}
		}
		const u8* const end = mem + size * 16;
		if (end > from)
			g.Transfer<index>(from, static_cast<u32>((end - from) / 16));
	}

	static bool take(GSState& g, GIFPath& p, const GIFTag& tag, const u8* from, const u8* mem, int index)
	{
		const u32 last = static_cast<u32>(tag.REGS >> (4 * ((tag.NREG ? tag.NREG : 16) - 1))) & 15;
		if ((last != GIF_REG_XYZ2 && last != GIF_REG_XYZF2) || (tag.PRE && (tag.PRIM & 7) != GS_TRIANGLESTRIP))
			return false;
		if (mem > from) // the registers these vertices go by may be in there
		{
			const u32 before = static_cast<u32>((mem - from) / 16);
			index == 1 ? g.Transfer<1>(from, before) : index == 2 ? g.Transfer<2>(from, before) : g.Transfer<3>(from, before);
		}
		p.SetTag(mem);
		g.m_q = 1.0f;
		if (tag.PRE)
		{
			GIFReg prim = {};
			prim.PRIM.U32[0] = tag.PRIM;
			(g.*g.m_fpGIFRegHandlers[GIF_A_D_REG_PRIM])(&prim);
		}
		const u8* data = mem + 16;
		Shape s;
		if (shape_of(p, s) && plain(g))
		{
			s.has_st ? s.has_rgba ? run_fog<true, true>(g, p, s, data) : run_fog<true, false>(g, p, s, data)
					 : s.has_rgba ? run_fog<false, true>(g, p, s, data) : run_fog<false, false>(g, p, s, data);
			p.nloop = 0;
		}
		else // PCSX2 goes on behind the tag
			index == 1 ? g.Transfer<1>(data, p.nloop * p.nreg) : index == 2 ? g.Transfer<2>(data, p.nloop * p.nreg) : g.Transfer<3>(data, p.nloop * p.nreg);
		return true;
	}
};

// GSVertexTrace keeps the table of its search functions to itself; an explicit instantiation may name it.
using TraceTable = void (*[2][2][2][2][4])(GSVertexTrace&, const void*, const u16*, int);
TraceTable& trace_table(GSVertexTrace& t);
template <TraceTable GSVertexTrace::*Member>
struct OpenTrace
{
	friend TraceTable& trace_table(GSVertexTrace& t) { return t.*Member; }
};
template struct OpenTrace<&GSVertexTrace::m_fmm>;

// The least and greatest position, colour and texture coordinate of a draw of triangles. PCSX2's GSVertexTraceFMM::FindMinMax goes by the
// indices, so it takes each vertex of a strip three times, with a division each time. This one takes it once: the vertices done so far are a range,
// and an index inside it is passed over. Only for draws where a triangle's three vertices count alike (smooth colours, or no colour wanted).
struct PS2GSStateAccess::Extent
{
	template <u32 tme, u32 fst, u32 color>
	static void find(GSVertexTrace& vt, const void* vertex, const u16* index, int count)
	{
		const GSDrawingContext* context = g_gs_renderer->m_context;
		GSVector4 tmin(FLT_MAX), tmax(-FLT_MAX);
		GSVector4i tnan = GSVector4i::zero(), cmin = GSVector4i::xffffffff(), cmax = GSVector4i::zero(), pmin = cmin, pmax = cmax;
		const GSVertex* RESTRICT v = static_cast<const GSVertex*>(vertex);

		const auto two = [&](const GSVertex& v0, const GSVertex& v1) {
			const GSVector4i a(v0.m[0]), b(v1.m[0]), c(v0.m[1]), d(v1.m[1]);
			if constexpr (color != 0)
			{
				cmin = cmin.min_u8(a.min_u8(b));
				cmax = cmax.max_u8(a.max_u8(b));
			}
			if constexpr (tme && !fst)
			{
				GSVector4 stq0 = GSVector4::cast(a), stq1 = GSVector4::cast(b);
				const GSVector4 st = stq0.xyxy(stq1) / stq0.wwww(stq1);
				stq0 = st.xyww(stq0);
				stq1 = st.zwww(stq1);
				const GSVector4 fine0 = stq0 == stq0, fine1 = stq1 == stq1; // not a NaN
				tmin = tmin.blend32(tmin.min(stq0), fine0);
				tmin = tmin.blend32(tmin.min(stq1), fine1);
				tmax = tmax.blend32(tmax.max(stq0), fine0);
				tmax = tmax.blend32(tmax.max(stq1), fine1);
				tnan |= ~GSVector4i::cast(fine0) | ~GSVector4i::cast(fine1);
			}
			else if constexpr (tme != 0)
			{
				const GSVector4 st0 = GSVector4(c.uph16()).xyxy(), st1 = GSVector4(d.uph16()).xyxy();
				tmin = tmin.min(st0.min(st1));
				tmax = tmax.max(st0.max(st1));
			}
			const GSVector4i p0 = c.upl16().blend32<0xc>(c.ywyw()), p1 = d.upl16().blend32<0xc>(d.ywyw());
			pmin = pmin.min_u32(p0.min_u32(p1));
			pmax = pmax.max_u32(p0.max_u32(p1));
		};

		u32 low = 0, size = 0; // the range that is done or waits as `held`
		const GSVertex* held = nullptr;
		for (int i = 0; i < count; i++)
		{
			const u32 at = index[i];
			if (at - low < size) [[likely]]
				continue;
			if (at == low + size)
				size++;
			else
				low = at, size = 1;
			if (held)
				two(*held, v[at]), held = nullptr;
			else
				held = &v[at];
		}
		if (held)
			two(*held, *held);

		const GSVector4 o(context->XYOFFSET), scale(1.0f / 16, 1.0f / 16, 2.0f, 1.0f);
		vt.m_min.p = (GSVector4(pmin) - o) * scale;
		vt.m_max.p = (GSVector4(pmax) - o) * scale;
		vt.m_min.p = vt.m_min.p.insert32<0, 2>(GSVector4::load(static_cast<float>(static_cast<u32>(pmin.extract32<2>()))));
		vt.m_max.p = vt.m_max.p.insert32<0, 2>(GSVector4::load(static_cast<float>(static_cast<u32>(pmax.extract32<2>()))));
		if constexpr (tme != 0)
		{
			const GSVector4 s = fst ? GSVector4(1.0f / 16, 1.0f).xxyy() : GSVector4(1 << context->TEX0.TW, 1 << context->TEX0.TH, 1, 1);
			vt.m_min.t = tmin * s;
			vt.m_max.t = tmax * s;
			if constexpr (!fst)
				vt.nan.value = tnan.mask() & ~4;
		}
		else
		{
			vt.m_min.t = GSVector4::zero();
			vt.m_max.t = GSVector4::zero();
			vt.nan.value = 0;
		}
		vt.m_min.c = color ? cmin.zzzz().u8to32() : GSVector4i::zero();
		vt.m_max.c = color ? cmax.zzzz().u8to32() : GSVector4i::zero();
	}

	template <u32 tme, u32 fst, u32 color>
	static void put(TraceTable& t)
	{
		t[color][fst][tme][1][GS_TRIANGLE_CLASS] = find<tme, tme ? fst : 0, color>;
		if (!color)
			t[color][fst][tme][0][GS_TRIANGLE_CLASS] = find<tme, tme ? fst : 0, color>;
	}

	static void install(GSState& g, bool own)
	{
		MULTI_ISA_SELECT(GSVertexTracePopulateFunctions)(g.m_vt); // PCSX2's
		if (!own)
			return;
		TraceTable& t = trace_table(g.m_vt);
		put<0, 0, 0>(t), put<0, 0, 1>(t), put<0, 1, 0>(t), put<0, 1, 1>(t);
		put<1, 0, 0>(t), put<1, 0, 1>(t), put<1, 1, 0>(t), put<1, 1, 1>(t);
	}
};

// For the test (ps2pcsx2wiretest <api> strips): a sum over everything the vertices of the last messages left behind.
struct PS2GSStateAccess::Sum
{
	static u64 mix(u64 sum, const void* data, size_t bytes)
	{
		const u8* p = static_cast<const u8*>(data);
		for (; bytes >= 8; p += 8, bytes -= 8)
		{
			u64 v;
			std::memcpy(&v, p, 8);
			sum = std::rotl((sum ^ v) * 0x9E3779B97F4A7C15ull, 29);
		}
		u64 rest = 0;
		std::memcpy(&rest, p, bytes);
		return std::rotl((sum ^ rest) * 0x9E3779B97F4A7C15ull, 29);
	}

	static inline u64 draws = 0; // so many at the last call: a draw split in two counts
	// `vertex` and `index`: where the queue ended at the last call; what lies before it is in the sum already.
	static u64 add(GSState& g, u64 sum, u32& vertex, u32& index)
	{
		const GSState::GSVertexBuff& v = *g.m_vertex;
		const GSState::GSIndexBuff& i = *g.m_index;
		const u32 from_v = std::min(vertex, v.tail) - std::min(std::min(vertex, v.tail), 3u), from_i = std::min(index, i.tail);
		sum = mix(sum, v.buff + from_v, (v.tail - from_v) * sizeof(GSVertex));
		sum = mix(sum, i.buff + from_i, (i.tail - from_i) * 2);
		vertex = v.tail, index = i.tail;
		const u32 numbers[] = {v.head, v.tail, v.next, i.tail, static_cast<u32>(g.m_dirty_gs_regs), std::bit_cast<u32>(g.m_q), g.m_vt.m_eq.value, g.m_vt.nan.value,
			static_cast<u32>(GSState::s_n - draws)};
		draws = GSState::s_n;
		sum = mix(sum, numbers, sizeof numbers);
		for (u32 n = 1; n <= 4; n++) // the ring goes on counting from draw to draw
			sum = mix(sum, &v.xy[(v.xy_tail - n) & 3], 16);
		sum = mix(sum, &g.m_v, sizeof g.m_v);
		if (i.tail)
			sum = mix(sum, &g.temp_draw_rect, 16);
		// Of 0 and -0 as the least coordinate each way keeps the one it met last; nothing that reads it tells them apart.
		const GSVector4 t[] = {g.m_vt.m_min.t + GSVector4::zero(), g.m_vt.m_max.t + GSVector4::zero()};
		sum = mix(sum, t, sizeof t);
		sum = mix(sum, &g.m_vt.m_min.p, 16), sum = mix(sum, &g.m_vt.m_max.p, 16);
		return mix(mix(sum, &g.m_vt.m_min.c, 16), &g.m_vt.m_max.c, 16);
	}
};
