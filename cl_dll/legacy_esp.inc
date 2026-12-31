#include "hud.h"
#include "cl_util.h"
#include "draw_util.h"
#include "usercmd.h"
#include "const.h"
#include "entity_state.h"
#include "cl_entity.h"
#include "triangleapi.h"
#include "event_api.h"
#include "pmtrace.h"
#include "pm_defs.h"
#include "ref_params.h"

namespace LegacyHUD {
static float g_eye[3];
static bool IsVisible( const float *from, const float *to )
{
	if( !from || !to || !gEngfuncs.pEventAPI )
		return false;

	pmtrace_t tr;
	float a[3] = { from[0], from[1], from[2] };
	float b[3] = { to[0], to[1], to[2] };

	gEngfuncs.pEventAPI->EV_PushPMStates();
	gEngfuncs.pEventAPI->EV_SetTraceHull( 2 ); // point hull
	gEngfuncs.pEventAPI->EV_PlayerTrace( a, b, PM_WORLD_ONLY, -1, &tr );
	gEngfuncs.pEventAPI->EV_PopPMStates();

	return tr.fraction >= 0.99f;
}

// Offsets from the hull center (hull: 72 tall standing, 36 ducking).
// Fallback only: a flat offset from the entity's origin, used when the real
// skeleton has no bone of the requested kind (bone == 0 head, 1 chest, 2 stomach).
static float BoneOffset( int bone, bool ducked )
{
	if( bone == 1 ) return ducked ? 4.0f  : 8.0f;   // chest
	if( bone == 2 ) return ducked ? 0.0f  : 0.0f;   // stomach
	float head = 22.0f;     // head
	return ducked ? head - 9.0f : head;
}

// Real bone position when the skeleton has one; otherwise the old flat
// offset from the entity's origin. bone: 0 head, 1 chest, 2 stomach.
static void GetAimPoint( cl_entity_t *ent, int bone, bool ducked, float *out )
{
	

	out[0] = ent->origin[0];
	out[1] = ent->origin[1];
	out[2] = ent->origin[2] + BoneOffset( bone, ducked );
}

static inline bool IsFiniteCoord( float v )
{
	return ( v == v ) && v > -100000.0f && v < 100000.0f;
}

static bool WorldToScreen2D( const float *world, float &x, float &y )
{
	if( !world || !gEngfuncs.pTriAPI || ScreenWidth <= 0 || ScreenHeight <= 0 )
		return false;

	float scr[3] = { 0, 0, 0 };
	float w[3] = { world[0], world[1], world[2] };

	if( gEngfuncs.pTriAPI->WorldToScreen( w, scr ))
		return false; // behind the camera / clipped

	float px = XPROJECT( scr[0] );
	float py = YPROJECT( scr[1] );
	if( !IsFiniteCoord( px ) || !IsFiniteCoord( py ))
		return false;

	x = px;
	y = py;
	return true;
}

// ---------------------------------------------------------------- batched 2D renderer
// Renders smooth anti-aliased quads in native screen pixels (* gHUD.m_flScale)
// using Xash3D's built-in *white texture. This replaces thousands of 1x1
// FillRGBABlend calls with a handful of GPU quad batches for high mobile FPS.
static bool g_triActive = false;
static int  g_triQuads  = 0;
static float g_triScale = 1.0f;
static const int TRI_MAX_QUADS_PER_BATCH = 220;

static inline bool CanUseTriAPI( void )
{
	return g_iXash != 0 &&
		gHUD.m_WhiteTex != 0 &&
		gEngfuncs.pTriAPI != NULL &&
		gEngfuncs.pTriAPI->Begin != NULL &&
		gEngfuncs.pTriAPI->End != NULL &&
		gEngfuncs.pTriAPI->Color4f != NULL &&
		gEngfuncs.pTriAPI->TexCoord2f != NULL &&
		gEngfuncs.pTriAPI->Vertex3f != NULL &&
		gEngfuncs.pTriAPI->RenderMode != NULL &&
		gEngfuncs.pTriAPI->Brightness != NULL &&
		gEngfuncs.pTriAPI->CullFace != NULL &&
		gRenderAPI.GL_SelectTexture != NULL &&
		gRenderAPI.GL_Bind != NULL;
}

static inline float HudScale( void )
{
	float s = gHUD.m_flScale;
	return ( s > 0.01f && s < 16.0f ) ? s : 1.0f;
}

static inline void FillAlphaFallback( int x, int y, int w, int h, int r, int g, int b, int a )
{
	if( w <= 0 || h <= 0 || a <= 0 || ScreenWidth <= 0 || ScreenHeight <= 0 )
		return;
	if( x + w <= 0 || x >= ScreenWidth || y + h <= 0 || y >= ScreenHeight )
		return;
	if( x < 0 ) { w += x; x = 0; }
	if( y < 0 ) { h += y; y = 0; }
	if( x + w > ScreenWidth )  w = ScreenWidth - x;
	if( y + h > ScreenHeight ) h = ScreenHeight - y;
	if( a > 255 ) a = 255;

	if( gEngfuncs.pfnFillRGBABlend )
		FillRGBABlend( x, y, w, h, r, g, b, a );
	else
		FillRGBA( x, y, w, h, r, g, b, a );
}

static void TriBegin( void )
{
	if( g_triActive || !CanUseTriAPI( ))
		return;
	g_triScale = HudScale();
	gEngfuncs.pTriAPI->Brightness( 1.0f );
	gEngfuncs.pTriAPI->CullFace( TRI_NONE );
	gRenderAPI.GL_SelectTexture( 0 );
	gRenderAPI.GL_Bind( 0, gHUD.m_WhiteTex );
	gEngfuncs.pTriAPI->RenderMode( kRenderTransAlpha );
	gEngfuncs.pTriAPI->Begin( TRI_QUADS );
	g_triActive = true;
	g_triQuads = 0;
}

static void TriEnd( void )
{
	if( !g_triActive )
		return;
	gEngfuncs.pTriAPI->End();
	gEngfuncs.pTriAPI->Color4f( 1.0f, 1.0f, 1.0f, 1.0f );
	gEngfuncs.pTriAPI->RenderMode( kRenderNormal );
	g_triActive = false;
	g_triQuads = 0;
}

static inline void TriEnsureSpace( int neededQuads )
{
	if( !g_triActive )
		return;
	if( g_triQuads + neededQuads > TRI_MAX_QUADS_PER_BATCH )
	{
		gEngfuncs.pTriAPI->End();
		gEngfuncs.pTriAPI->Begin( TRI_QUADS );
		g_triQuads = 0;
	}
}

// Emits one quad in HUD coordinates (scaled inside to true native pixels)
static inline void TriQuadRGBA(
	float x0, float y0, float r0, float g0, float b0, float a0,
	float x1, float y1, float r1, float g1, float b1, float a1,
	float x2, float y2, float r2, float g2, float b2, float a2,
	float x3, float y3, float r3, float g3, float b3, float a3 )
{
	TriEnsureSpace( 1 );
	const float s = g_triScale;
	gEngfuncs.pTriAPI->Color4f( r0, g0, b0, a0 );
	gEngfuncs.pTriAPI->TexCoord2f( 0.5f, 0.5f );
	gEngfuncs.pTriAPI->Vertex3f( x0 * s, y0 * s, 0.0f );

	gEngfuncs.pTriAPI->Color4f( r1, g1, b1, a1 );
	gEngfuncs.pTriAPI->TexCoord2f( 0.5f, 0.5f );
	gEngfuncs.pTriAPI->Vertex3f( x1 * s, y1 * s, 0.0f );

	gEngfuncs.pTriAPI->Color4f( r2, g2, b2, a2 );
	gEngfuncs.pTriAPI->TexCoord2f( 0.5f, 0.5f );
	gEngfuncs.pTriAPI->Vertex3f( x2 * s, y2 * s, 0.0f );

	gEngfuncs.pTriAPI->Color4f( r3, g3, b3, a3 );
	gEngfuncs.pTriAPI->TexCoord2f( 0.5f, 0.5f );
	gEngfuncs.pTriAPI->Vertex3f( x3 * s, y3 * s, 0.0f );
	++g_triQuads;
}

static inline void TriRect( float x, float y, float w, float h, int r, int g, int b, int a )
{
	if( w <= 0.0f || h <= 0.0f || a <= 0 )
		return;
	if( g_triActive )
	{
		float rf = r * ( 1.0f / 255.0f );
		float gf = g * ( 1.0f / 255.0f );
		float bf = b * ( 1.0f / 255.0f );
		float af = ( a > 255 ? 255 : a ) * ( 1.0f / 255.0f );
		TriQuadRGBA(
			x,     y,     rf, gf, bf, af,
			x + w, y,     rf, gf, bf, af,
			x + w, y + h, rf, gf, bf, af,
			x,     y + h, rf, gf, bf, af );
	}
	else
	{
		FillAlphaFallback( (int)x, (int)y, (int)w, (int)h, r, g, b, a );
	}
}

// Fast smooth corner arc helper (only 5 segments per corner in native pixels)
static void FillRoundedRect( float x, float y, float w, float h, float rad, int r, int g, int b, int a )
{
	if( w <= 0.0f || h <= 0.0f || a <= 0 )
		return;
	float maxR = ( w < h ? w : h ) * 0.5f;
	if( rad > maxR ) rad = maxR;

	if( !g_triActive || rad < 1.0f )
	{
		TriRect( x, y, w, h, r, g, b, a );
		return;
	}

	const float rf = r * ( 1.0f / 255.0f );
	const float gf = g * ( 1.0f / 255.0f );
	const float bf = b * ( 1.0f / 255.0f );
	const float af = ( a > 255 ? 255 : a ) * ( 1.0f / 255.0f );

	// Center vertical strip + left/right side strips (3 quads)
	TriRect( x + rad,     y,       w - rad * 2.0f, h,            r, g, b, a );
	TriRect( x,           y + rad, rad,            h - rad * 2.0f, r, g, b, a );
	TriRect( x + w - rad, y + rad, rad,            h - rad * 2.0f, r, g, b, a );

	// 4 rounded corner fans (degenerate quads, 4 slices per corner)
	const int segs = 4;
	const float cx[4] = { x + rad, x + w - rad, x + w - rad, x + rad };
	const float cy[4] = { y + rad, y + rad,     y + h - rad, y + h - rad };
	const float a0[4] = { (float)M_PI, (float)( 1.5 * M_PI ), 0.0f, (float)( 0.5 * M_PI ) };

	for( int c = 0; c < 4; ++c )
	{
		for( int s = 0; s < segs; ++s )
		{
			float t0 = a0[c] + (float)s * ( (float)M_PI * 0.5f / (float)segs );
			float t1 = a0[c] + (float)( s + 1 ) * ( (float)M_PI * 0.5f / (float)segs );
			float p0x = cx[c] + cosf( t0 ) * rad;
			float p0y = cy[c] + sinf( t0 ) * rad;
			float p1x = cx[c] + cosf( t1 ) * rad;
			float p1y = cy[c] + sinf( t1 ) * rad;

			TriQuadRGBA(
				cx[c], cy[c], rf, gf, bf, af,
				p0x,   p0y,   rf, gf, bf, af,
				p1x,   p1y,   rf, gf, bf, af,
				cx[c], cy[c], rf, gf, bf, af );
		}
	}
}

static void StrokeRoundedRect( float x, float y, float w, float h, float rad, float thick, int r, int g, int b, int a )
{
	if( w <= 1.0f || h <= 1.0f || thick <= 0.0f || a <= 0 )
		return;
	float maxR = ( w < h ? w : h ) * 0.5f;
	if( rad > maxR ) rad = maxR;

	if( !g_triActive || rad < 1.0f )
	{
		TriRect( x,             y,             w,     thick,          r, g, b, a );
		TriRect( x,             y + h - thick, w,     thick,          r, g, b, a );
		TriRect( x,             y + thick,     thick, h - thick * 2,  r, g, b, a );
		TriRect( x + w - thick, y + thick,     thick, h - thick * 2,  r, g, b, a );
		return;
	}

	const float rf = r * ( 1.0f / 255.0f );
	const float gf = g * ( 1.0f / 255.0f );
	const float bf = b * ( 1.0f / 255.0f );
	const float af = ( a > 255 ? 255 : a ) * ( 1.0f / 255.0f );

	// 4 straight edges
	TriRect( x + rad,       y,             w - rad * 2.0f, thick,          r, g, b, a );
	TriRect( x + rad,       y + h - thick, w - rad * 2.0f, thick,          r, g, b, a );
	TriRect( x,             y + rad,       thick,          h - rad * 2.0f, r, g, b, a );
	TriRect( x + w - thick, y + rad,       thick,          h - rad * 2.0f, r, g, b, a );

	// 4 smooth corner arcs
	const int segs = 4;
	const float rIn = ( rad - thick > 0.0f ) ? ( rad - thick ) : 0.0f;
	const float cx[4] = { x + rad, x + w - rad, x + w - rad, x + rad };
	const float cy[4] = { y + rad, y + rad,     y + h - rad, y + h - rad };
	const float a0[4] = { (float)M_PI, (float)( 1.5 * M_PI ), 0.0f, (float)( 0.5 * M_PI ) };

	for( int c = 0; c < 4; ++c )
	{
		for( int s = 0; s < segs; ++s )
		{
			float t0 = a0[c] + (float)s * ( (float)M_PI * 0.5f / (float)segs );
			float t1 = a0[c] + (float)( s + 1 ) * ( (float)M_PI * 0.5f / (float)segs );
			float ct0 = cosf( t0 ), st0 = sinf( t0 );
			float ct1 = cosf( t1 ), st1 = sinf( t1 );

			TriQuadRGBA(
				cx[c] + ct0 * rIn, cy[c] + st0 * rIn, rf, gf, bf, af,
				cx[c] + ct0 * rad, cy[c] + st0 * rad, rf, gf, bf, af,
				cx[c] + ct1 * rad, cy[c] + st1 * rad, rf, gf, bf, af,
				cx[c] + ct1 * rIn, cy[c] + st1 * rIn, rf, gf, bf, af );
		}
	}
}

// Smooth anti-aliased ring ribbon using a precomputed unit-circle LUT.
// Uses only 2 feathered bands (inner 0->af, outer af->0) = 1 single GPU batch
// with zero per-frame cosf/sinf calls and minimal mobile fill-rate overdraw.
static void DrawRingAA( float cx, float cy, float radius, float halfWidth, int segs, int r, int g, int b, int a )
{
	if( !g_triActive || radius <= 0.5f || halfWidth <= 0.05f || a <= 0 )
		return;

	static const int MAX_RING_SEGS = 64;
	static bool lutInit = false;
	static float lutCos[MAX_RING_SEGS + 1];
	static float lutSin[MAX_RING_SEGS + 1];
	if( !lutInit )
	{
		for( int i = 0; i <= MAX_RING_SEGS; ++i )
		{
			float t = (float)( i * ( 2.0 * M_PI ) / (double)MAX_RING_SEGS );
			lutCos[i] = cosf( t );
			lutSin[i] = sinf( t );
		}
		lutInit = true;
	}

	// Pick an exact divisor of MAX_RING_SEGS so we reuse the cached table with zero trig calls
	int step = 1;
	if( segs <= 32 )      step = 2; // 32 segments (64 quads)
	else                  step = 1; // 64 segments (128 quads)

	const float rf = r * ( 1.0f / 255.0f );
	const float gf = g * ( 1.0f / 255.0f );
	const float bf = b * ( 1.0f / 255.0f );
	const float af = ( a > 255 ? 255 : a ) * ( 1.0f / 255.0f );

	const float rIn  = ( radius - halfWidth > 0.0f ) ? ( radius - halfWidth ) : 0.0f;
	const float rMid = radius;
	const float rOut = radius + halfWidth;

	const int count = MAX_RING_SEGS / step;
	TriEnsureSpace( count * 2 );

	float c0 = lutCos[0];
	float s0 = lutSin[0];
	for( int i = step; i <= MAX_RING_SEGS; i += step )
	{
		const float c1 = lutCos[i];
		const float s1 = lutSin[i];

		// Inner AA feather (alpha 0 -> af)
		TriQuadRGBA(
			cx + c0 * rIn,  cy + s0 * rIn,  rf, gf, bf, 0.0f,
			cx + c0 * rMid, cy + s0 * rMid, rf, gf, bf, af,
			cx + c1 * rMid, cy + s1 * rMid, rf, gf, bf, af,
			cx + c1 * rIn,  cy + s1 * rIn,  rf, gf, bf, 0.0f );

		// Outer AA feather (alpha af -> 0)
		TriQuadRGBA(
			cx + c0 * rMid, cy + s0 * rMid, rf, gf, bf, af,
			cx + c0 * rOut, cy + s0 * rOut, rf, gf, bf, 0.0f,
			cx + c1 * rOut, cy + s1 * rOut, rf, gf, bf, 0.0f,
			cx + c1 * rMid, cy + s1 * rMid, rf, gf, bf, af );

		c0 = c1;
		s0 = s1;
	}
}

static void DrawHeadMarker( float cx, float cy, float radius, int r, int g, int b )
{
	if( radius < 2.2f ) radius = 2.2f;
	if( radius > 5.0f ) radius = 5.0f;

	if( !g_triActive )
	{
		int s = (int)( radius * 2.0f );
		FillAlphaFallback( (int)( cx - radius ), (int)( cy - radius ), s, s, r, g, b, 240 );
		return;
	}

	const int segs = 10;
	const float step = (float)( 2.0 * M_PI ) / (float)segs;
	const float rOut = radius + 1.1f;

	const float rf = r * ( 1.0f / 255.0f );
	const float gf = g * ( 1.0f / 255.0f );
	const float bf = b * ( 1.0f / 255.0f );

	for( int i = 0; i < segs; ++i )
	{
		float t0 = (float)i * step;
		float t1 = (float)( i + 1 ) * step;
		float c0 = cosf( t0 ), s0 = sinf( t0 );
		float c1 = cosf( t1 ), s1 = sinf( t1 );

		// Dark contrast outline
		TriQuadRGBA(
			cx, cy, 0.03f, 0.05f, 0.08f, 0.72f,
			cx + c0 * rOut, cy + s0 * rOut, 0.03f, 0.05f, 0.08f, 0.72f,
			cx + c1 * rOut, cy + s1 * rOut, 0.03f, 0.05f, 0.08f, 0.72f,
			cx, cy, 0.03f, 0.05f, 0.08f, 0.72f );

		// Bright inner dot
		TriQuadRGBA(
			cx, cy, rf, gf, bf, 0.96f,
			cx + c0 * radius, cy + s0 * radius, rf, gf, bf, 0.96f,
			cx + c1 * radius, cy + s1 * radius, rf, gf, bf, 0.96f,
			cx, cy, rf, gf, bf, 0.96f );
	}
}

static bool ClipLineToViewport( float &x0, float &y0, float &x1, float &y1 )
{
	const float xmin = 0.0f;
	const float ymin = 0.0f;
	const float xmax = (float)( ScreenWidth - 1 );
	const float ymax = (float)( ScreenHeight - 1 );

	float dx = x1 - x0;
	float dy = y1 - y0;
	float t0 = 0.0f;
	float t1 = 1.0f;

	float p[4] = { -dx, dx, -dy, dy };
	float q[4] = { x0 - xmin, xmax - x0, y0 - ymin, ymax - y0 };

	for( int i = 0; i < 4; i++ )
	{
		if( p[i] == 0.0f )
		{
			if( q[i] < 0.0f )
				return false;
		}
		else
		{
			float r = q[i] / p[i];
			if( p[i] < 0.0f )
			{
				if( r > t1 ) return false;
				if( r > t0 ) t0 = r;
			}
			else
			{
				if( r < t0 ) return false;
				if( r < t1 ) t1 = r;
			}
		}
	}

	float nx0 = x0 + t0 * dx;
	float ny0 = y0 + t0 * dy;
	float nx1 = x0 + t1 * dx;
	float ny1 = y0 + t1 * dy;
	x0 = nx0; y0 = ny0;
	x1 = nx1; y1 = ny1;
	return true;
}

// Smooth anti-aliased line ribbon: 2 feathered quads total (instead of 1,200 1x1 calls!)
static void Line( int ix0, int iy0, int ix1, int iy1, int r, int g, int b, int a )
{
	if( ScreenWidth <= 0 || ScreenHeight <= 0 || a <= 0 )
		return;

	float x0 = (float)ix0;
	float y0 = (float)iy0;
	float x1 = (float)ix1;
	float y1 = (float)iy1;
	if( !ClipLineToViewport( x0, y0, x1, y1 ))
		return;

	if( !g_triActive )
	{
		// Fast low-cost fallback when TriAPI is unavailable
		float fdx = x1 - x0, fdy = y1 - y0;
		int steps = (int)( sqrtf( fdx * fdx + fdy * fdy ) / 4.0f );
		if( steps < 1 ) steps = 1;
		if( steps > 120 ) steps = 120;
		for( int i = 0; i <= steps; ++i )
		{
			float t = (float)i / (float)steps;
			FillAlphaFallback( (int)( x0 + fdx * t ), (int)( y0 + fdy * t ), 2, 2, r, g, b, a );
		}
		return;
	}

	float dx = x1 - x0;
	float dy = y1 - y0;
	float len = sqrtf( dx * dx + dy * dy );
	if( len < 0.5f )
		return;

	// Feathered width in native pixels converted back to HUD coords
	float invS = 1.0f / g_triScale;
	float halfW = 1.35f * invS;
	float nx = ( -dy / len ) * halfW;
	float ny = (  dx / len ) * halfW;

	const float rf = r * ( 1.0f / 255.0f );
	const float gf = g * ( 1.0f / 255.0f );
	const float bf = b * ( 1.0f / 255.0f );
	const float af = ( a > 255 ? 255 : a ) * ( 1.0f / 255.0f );

	// Left feather (0 -> af)
	TriQuadRGBA(
		x0 + nx, y0 + ny, rf, gf, bf, 0.0f,
		x0,      y0,      rf, gf, bf, af,
		x1,      y1,      rf, gf, bf, af,
		x1 + nx, y1 + ny, rf, gf, bf, 0.0f );

	// Right feather (af -> 0)
	TriQuadRGBA(
		x0,      y0,      rf, gf, bf, af,
		x0 - nx, y0 - ny, rf, gf, bf, 0.0f,
		x1 - nx, y1 - ny, rf, gf, bf, 0.0f,
		x1,      y1,      rf, gf, bf, af );
}

static bool outline, fillBox;
static void DrawBox( int x, int y, int w, int h, int r, int g, int b )
{
	if( w <= 0 || h <= 0 || ScreenWidth <= 0 || ScreenHeight <= 0 )
		return;

	const float t = g_triActive ? ( 1.0f / g_triScale ) : 1.0f;
	float fx = (float)x, fy = (float)y, fw = (float)w, fh = (float)h;

	// Subtle tinted interior wash
	if(fillBox) TriRect( fx + t, fy + t, fw - t * 2.0f, fh - t * 2.0f, r, g, b, 24 );

	if(outline) {
		// Outer dark contrast border
		TriRect( fx - t,  fy - t,  fw + t * 2.0f, t,  6, 10, 16, 175 );
		TriRect( fx - t,  fy + fh, fw + t * 2.0f, t,  6, 10, 16, 175 );
		TriRect( fx - t,  fy,      t,             fh, 6, 10, 16, 175 );
		TriRect( fx + fw, fy,      t,             fh, 6, 10, 16, 175 );

		// Inner dark hairline
		if( fw > t * 4.0f && fh > t * 4.0f )
		{
			TriRect( fx + t,          fy + t,          fw - t * 2.0f, t,             6, 10, 16, 125 );
			TriRect( fx + t,          fy + fh - t * 2, fw - t * 2.0f, t,             6, 10, 16, 125 );
			TriRect( fx + t,          fy + t * 2.0f,   t,             fh - t * 4.0f, 6, 10, 16, 125 );
			TriRect( fx + fw - t * 2, fy + t * 2.0f,   t,             fh - t * 4.0f, 6, 10, 16, 125 );
		}

		}
	// Crisp main frame
	TriRect( fx,          fy,          fw, t,             r, g, b, 240 );
	TriRect( fx,          fy + fh - t, fw, t,             r, g, b, 240 );
	TriRect( fx,          fy + t,      t,  fh - t * 2.0f, r, g, b, 240 );
	TriRect( fx + fw - t, fy + t,      t,  fh - t * 2.0f, r, g, b, 240 );
}

static void DrawCornerBox( int x, int y, int w, int h, int r, int g, int b )
{
	if( w <= 0 || h <= 0 || ScreenWidth <= 0 || ScreenHeight <= 0 )
		return;

	float fx = (float)x, fy = (float)y, fw = (float)w, fh = (float)h;
	float lw = fw / 3.0f; if( lw < 3.0f ) lw = 3.0f; if( lw > fw * 0.5f ) lw = fw * 0.5f;
	float lh = fh / 4.0f; if( lh < 3.0f ) lh = 3.0f; if( lh > fh * 0.5f ) lh = fh * 0.5f;
	const float t = g_triActive ? ( 1.25f / g_triScale ) : 1.0f;

	if(fillBox) TriRect( fx + t, fy + t, fw - t * 2.0f, fh - t * 2.0f, r, g, b, 20 );

	if(outline) {
		// Outer dark shadow behind each corner bracket
		const int sr = 6, sg = 10, sb = 16, sa = 185;
		TriRect( fx - t,          fy - t,          lw + t * 2.0f, t * 3.0f, sr, sg, sb, sa );
		TriRect( fx - t,          fy - t,          t * 3.0f,      lh + t * 2.0f, sr, sg, sb, sa );
		TriRect( fx + fw - lw - t, fy - t,         lw + t * 2.0f, t * 3.0f, sr, sg, sb, sa );
		TriRect( fx + fw - t * 2, fy - t,          t * 3.0f,      lh + t * 2.0f, sr, sg, sb, sa );
		TriRect( fx - t,          fy + fh - t * 2, lw + t * 2.0f, t * 3.0f, sr, sg, sb, sa );
		TriRect( fx - t,          fy + fh - lh - t, t * 3.0f,     lh + t * 2.0f, sr, sg, sb, sa );
		TriRect( fx + fw - lw - t, fy + fh - t * 2, lw + t * 2.0f, t * 3.0f, sr, sg, sb, sa );
		TriRect( fx + fw - t * 2, fy + fh - lh - t, t * 3.0f,     lh + t * 2.0f, sr, sg, sb, sa );

		}
	// Bright crisp brackets
	TriRect( fx,          fy,          lw, t,      r, g, b, 245 );
	TriRect( fx,          fy + t,      t,  lh - t, r, g, b, 245 );
	TriRect( fx + fw - lw, fy,         lw, t,      r, g, b, 245 );
	TriRect( fx + fw - t, fy + t,      t,  lh - t, r, g, b, 245 );
	TriRect( fx,          fy + fh - t, lw, t,      r, g, b, 245 );
	TriRect( fx,          fy + fh - lh, t, lh - t, r, g, b, 245 );
	TriRect( fx + fw - lw, fy + fh - t, lw, t,     r, g, b, 245 );
	TriRect( fx + fw - t, fy + fh - lh, t, lh - t, r, g, b, 245 );
}

static void DrawRoundedBox( int x, int y, int w, int h, int r, int g, int b )
{
	if( w <= 0 || h <= 0 || ScreenWidth <= 0 || ScreenHeight <= 0 )
		return;

	float rad = (float)w * 0.2f;
	if( rad > 8.0f ) rad = 8.0f;
	if( rad < 2.0f ) rad = 2.0f;
	const float t = g_triActive ? ( 1.25f / g_triScale ) : 1.0f;

	if(fillBox) FillRoundedRect( (float)x, (float)y, (float)w, (float)h, rad, r, g, b, 26 );
	if(outline) StrokeRoundedRect( (float)x - t, (float)y - t, (float)w + t * 2.0f, (float)h + t * 2.0f, rad + t, t * 1.1f, 6, 10, 16, 160 );
	StrokeRoundedRect( (float)x, (float)y, (float)w, (float)h, rad, t, r, g, b, 242 );
}

struct PendingLabel
{
	int x, y, width;
	int tr, tg, tb;
	char text[64];
};

static void QueueLabelPill(
	PendingLabel *labels, int &labelCount, int maxLabels,
	int centerX, int y, const char *text,
	int tr, int tg, int tb, int br, int bg, int bb, int charH, int widthLimit=0 )
{
	if( !text || !text[0] || charH <= 0 )
		return;

	char compact[68];
    if(widthLimit>0){
        size_t n=0;
        for(const unsigned char *p=(const unsigned char*)text; *p && n<sizeof(compact)-4; ++p){
            if(p[0]=='^' && p[1]>='0' && p[1]<='9'){++p;continue;}
            if(*p>=32 && *p!=92) compact[n++]=*p;
        }
        compact[n]=0;
        if(DrawUtils::HudStringLen(compact,1.0f)>widthLimit){
            const int dots=DrawUtils::HudStringLen("...",1.0f);
            while(n && DrawUtils::HudStringLen(compact,1.0f)+dots>widthLimit){
                do{--n;}while(n && (compact[n]&0xc0)==0x80);
                compact[n]=0;
            }
            memcpy(compact+n,"...",4);
        }
        text=compact;
    }
    int textW = DrawUtils::HudStringLen( text, 1.0f );
	if( textW <= 0 )
		return;

	const int padX = 5;
	const int padY = 2;
	int pillW = textW + padX * 2;
	int pillH = charH + padY * 2;
	int px = centerX - pillW / 2;

	if( px + pillW <= 0 || px >= ScreenWidth || y + pillH <= 0 || y >= ScreenHeight )
		return;

	if(labelCount>=maxLabels || pillW>ScreenWidth || pillH>ScreenHeight)return;
    if(px<0)px=0;
    if(px>ScreenWidth-pillW)px=ScreenWidth-pillW;
    if(y<0)y=0;
    if(y>ScreenHeight-pillH)y=ScreenHeight-pillH;
    for(int n=0;n<labelCount;++n){
        const PendingLabel &other=labels[n];
        int ox=other.x-padX,oy=other.y-padY;
        if(px<ox+other.width+1 && ox<px+pillW+1 && y<oy+pillH+1 && oy<y+pillH+1)return;
    }
    const float t = g_triActive ? ( 1.0f / g_triScale ) : 1.0f;
    FillRoundedRect( (float)px, (float)y, (float)pillW, (float)pillH, 4.0f, 8, 11, 19, 226 );
	StrokeRoundedRect( (float)px, (float)y, (float)pillW, (float)pillH, 4.0f, t, br, bg, bb, 75 );

	if( labelCount < maxLabels )
	{
		PendingLabel &pl = labels[labelCount++];
		pl.width=pillW;
        pl.x = px + padX;
		pl.y = y + padY;
		pl.tr = tr; pl.tg = tg; pl.tb = tb;
		strncpy( pl.text, text, sizeof( pl.text ) - 1 );
		pl.text[sizeof( pl.text ) - 1] = '\0';
	}
}

#define CH_TEAM_T  1
#define CH_TEAM_CT 2

// team_id is never filled in by this client; teamnumber is the real field
static int LocalTeam( cl_entity_t *local )
{
	if( !local )
		return 0;

	int idx = gHUD.m_Scoreboard.m_iPlayerNum;
	if( idx <= 0 || idx > MAX_PLAYERS )
		idx = local->index;
	if( idx <= 0 || idx > MAX_PLAYERS )
		return 0;
	return g_PlayerExtraInfo[idx].teamnumber;
}

static inline bool IsPlayingTeam( int team )
{
	return team == CH_TEAM_T || team == CH_TEAM_CT;
}



// Valid, alive, drawable player? (not the local player)
struct Sample {
	float origin[3], time;
	int team, message;
	bool valid;
	bool recent(float now, int t, int msg, float ttl) const {
		return valid && team==t && message==msg && now>=time && now-time<ttl;
	}
};
static Sample history[MAX_PLAYERS+1];
static int previousLocal, previousTeam;
static float previousTime;
static void ResetHistory() {
	memset(history,0,sizeof(history));
	previousTime=0; previousLocal=previousTeam=0;
}

// Missing settings use the previous palette when this client runs on an older engine.
static int PaletteValue(const char *key, int fallback)
{
	const auto *var = gEngfuncs.pfnGetCvarPointer ? gEngfuncs.pfnGetCvarPointer(key) : nullptr;
	return var && var->value >= 0 && var->value <= 0xFFFFFF ? (int)var->value : fallback;
}
#define HUD_RGB(v) (((v)>>16)&255), (((v)>>8)&255), ((v)&255)

static void DrawESP(unsigned char *live, int capacity, int *counts, int frame=0, const unsigned char *teams=nullptr, const unsigned char *confirmed=nullptr)
{
	if( ScreenWidth <= 0 || ScreenHeight <= 0 )
		return;

	cl_entity_t *local = gEngfuncs.GetLocalPlayer();
	if( !local )
		return;

	if( !live || !counts || local->index < 1 || local->index > MAX_PLAYERS || local->index > capacity ) return;
	const int localTeam = teams ? teams[local->index] : LocalTeam( local );
	int maxClients = gEngfuncs.GetMaxClients();
	if(maxClients > capacity) maxClients = capacity;
	const float now = gEngfuncs.GetClientTime();
	if(now < previousTime || previousLocal != local->index || previousTeam != localTeam ||
		now-previousTime > 1.0f) ResetHistory();
	previousTime=now; previousLocal=local->index; previousTeam=localTeam;
	const float ttl = fminf(1.0f,fmaxf(0.0f,gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_history")));
	const float limit = gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_max_distance");
	outline=gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_outline")!=0;
	fillBox=gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_fill")!=0;
	const bool showEnemy=gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_enemies")!=0;
	const bool showTeam = gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_teammates") != 0;
	const int ctRGB = PaletteValue("z0h1xx3d_esp_color_ct",0x8F92FF);
	const int tRGB = PaletteValue("z0h1xx3d_esp_color_t",0xC974FF);
	const int visibleRGB = PaletteValue("z0h1xx3d_esp_color_visible",0x40EE94);
	const int lineRGB = PaletteValue("z0h1xx3d_esp_color_line",0xFFFFFF);
	const int nameRGB = PaletteValue("z0h1xx3d_esp_color_name",0xEEF6FF);
	const int distanceRGB = PaletteValue("z0h1xx3d_esp_color_distance",0xC4DCF8);
	const int weaponRGB = PaletteValue("z0h1xx3d_esp_color_weapon",0xE9EAF4);
	const bool highlight = PaletteValue("z0h1xx3d_esp_visible_override",1)!=0;
	const bool matchLines = PaletteValue("z0h1xx3d_esp_line_match",1)!=0;
	const bool boxes=gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_box")!=0;
	int boxMode = (int)gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_style");
	if(boxMode<1 || boxMode>3) boxMode=1;
	int charH = gHUD.GetCharHeight();
	if( charH <= 0 )
		charH = 14;

	const int maxLabels = MAX_PLAYERS * 3;
	PendingLabel labels[MAX_PLAYERS * 3];
	int labelCount = 0;

	TriBegin();

	for( int i = 1; i <= maxClients && i <= MAX_PLAYERS; i++ )
	{
		Sample &last=history[i];
		const bool self=i==local->index;
		if(self) { last.valid=false; continue; }
		cl_entity_t *ent=gEngfuncs.GetEntityByIndex(i);
		const int team=teams ? teams[i] : g_PlayerExtraInfo[i].teamnumber;
		int reject=0;
		if(!ent || !ent->player || ent->index!=i || !ent->model || !ent->curstate.modelindex) reject=1;
		else if((ent->curstate.effects & EF_NODRAW) ||
			(local->curstate.iuser1==4 && local->curstate.iuser2==i)) reject=3;
		else if(g_PlayerExtraInfo[i].dead) reject=4;
		else if(ent->curstate.spectator) {
			// V2 GoldSrc requires a live HUD slot and a matching rendered pose.
			// V1 and native Xash retain their original walking-player check.
			const bool current = teams && ent->curstate.messagenum==frame;
			const bool body = confirmed ? confirmed[i]!=0 :
				(ent->curstate.movetype==MOVETYPE_WALK && ent->curstate.solid!=SOLID_NOT);
			if(!current || !body || !IsPlayingTeam(g_PlayerExtraInfo[i].teamnumber)) reject=3;
		}
		if(!reject && !IsPlayingTeam(team)) reject=5;
		if(!reject && !self && !(team==localTeam ? showTeam : showEnemy)) reject=6;
		if(reject) { counts[reject]++; last.valid=false; continue; }

		const int msg=ent->curstate.messagenum;
		// The local entity may update independently of the incoming frame.
		const bool stale=teams ? msg!=frame : msg<local->curstate.messagenum;
		if(!IsFiniteCoord(ent->origin[0]) || !IsFiniteCoord(ent->origin[1]) ||
			!IsFiniteCoord(ent->origin[2]) || msg<=0) {
			counts[1]++; last.valid=false; continue;
		}
		if(stale) {
			counts[2]++;
			if(!last.recent(now,team,msg,ttl)) { last.valid=false; continue; }
		} else {
			for(int k=0;k<3;k++) last.origin[k]=ent->origin[k];
			if(!last.valid || last.message!=msg || last.team!=team) last.time=now;
			if(now-last.time>1.0f) { counts[2]++; continue; }
			last.message=msg; last.team=team; last.valid=true;
		}
		float square=0;
		for(int k=0;k<3;k++) {
			const float delta=(last.origin[k]-g_eye[k])*0.0254f;
			square+=delta*delta;
		}
		if(!self && limit>0 && square>limit*limit) { counts[7]++; continue; }
		if(stale) {
			float sx,sy;
			if(WorldToScreen2D(last.origin,sx,sy) && sx>=0 && sy>=0 && sx<ScreenWidth && sy<ScreenHeight) {
				const int before=labelCount;
				QueueLabelPill(labels,labelCount,maxLabels,(int)sx,(int)sy,"LAST SEEN",255,213,145,220,150,70,charH);
				if(labelCount>before) counts[10]++;
			}
			continue;
		}
		counts[8]++;
		const bool ducked = ent->curstate.usehull != 0;
		const float height=ent->curstate.maxs[2]-ent->curstate.mins[2];
		const bool hull=height>=24 && height<=96;
		const float half=ducked ? 18.0f : 36.0f;
		float top[3]    = { ent->origin[0], ent->origin[1], ent->origin[2] + (hull ? ent->curstate.maxs[2] : half) };
		float bottom[3] = { ent->origin[0], ent->origin[1], ent->origin[2] + (hull ? ent->curstate.mins[2] : -half) };

		float tx, ty, bx, by;
		if( !WorldToScreen2D( top, tx, ty ) || !WorldToScreen2D( bottom, bx, by ))
			continue;

		int h = (int)( by - ty );
		if( h < 4 || h > ScreenHeight * 4 )
			continue;
		int w = (int)(h * (ducked ? (2.0f/2.6f) : (2.0f/4.6f)) + 0.5f);
		int x = (int)((tx+bx)*0.5f) - w / 2;
		int y = (int)ty;

		if( x + w < 0 || x >= ScreenWidth || y + h < 0 || y >= ScreenHeight )
			continue;

		int color = team == CH_TEAM_CT ? ctRGB : tRGB;
		if( highlight && !self ) {
			float head[3]; GetAimPoint( ent, 0, ducked, head );
			if( IsVisible( g_eye, head )) color = visibleRGB;
		}
		const int r = color>>16, g = (color>>8)&255, b = color&255;
		const int snap = matchLines ? color : lineRGB;

		counts[8]--; live[i]=1;
		if(boxes) counts[9]++; else boxMode=0;
		if( boxMode == 1 )      DrawBox( x, y, w, h, r, g, b );
		else if( boxMode == 2 ) DrawCornerBox( x, y, w, h, r, g, b );
		else if( boxMode == 3 ) DrawRoundedBox( x, y, w, h, r, g, b );

		if( gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_lines"))
			Line( ScreenWidth / 2, ScreenHeight - 1, (int)bx, (int)by, HUD_RGB(snap), 190 );

		// The engine supplies the skeleton head marker.
		const int centerX = x + w / 2;
		const int pillH = charH + 4;
		const int pillGap = 3;

		hud_player_info_t info = {};
		gEngfuncs.pfnGetPlayerInfo(i,&info);
		const char *name = info.name && info.name[0] ? info.name : (self ? "You" : "");
		if( gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_names") && name[0] )
		{
			int nameY = y - pillH - pillGap;
			if( nameY + pillH > 0 && nameY < ScreenHeight )
				QueueLabelPill( labels, labelCount, maxLabels, centerX, nameY, name, HUD_RGB(nameRGB), r, g, b, charH, charH*(h<6*charH?6:11) );
		}

		int below = y + h + pillGap;

		if( !self && gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_distance"))
		{
			float dx = ent->origin[0] - g_eye[0];
			float dy = ent->origin[1] - g_eye[1];
			float dz = ent->origin[2] - g_eye[2];
			int meters = (int)( sqrtf( dx * dx + dy * dy + dz * dz ) * 0.0254f + 0.5f );
			char buf[16];
			snprintf( buf, sizeof( buf ), "%d m", meters );
			if( below + pillH > 0 && below < ScreenHeight )
				QueueLabelPill( labels, labelCount, maxLabels, centerX, below, buf, HUD_RGB(distanceRGB), 92, 148, 212, charH );
			below += pillH + 2;
		}

		if( gEngfuncs.pfnGetCvarFloat("z0h1xx3d_esp_tags") && below + pillH > 0 && below < ScreenHeight )
		{
			if( g_PlayerExtraInfo[i].has_c4 )
				QueueLabelPill( labels, labelCount, maxLabels, centerX, below, "C4", 255, 190, 72, 255, 152, 36, charH );
			else if( g_PlayerExtraInfo[i].vip )
				QueueLabelPill( labels, labelCount, maxLabels, centerX, below, "VIP", 255, 232, 92, 255, 214, 58, charH );
			else if(ent->curstate.weaponmodel>0 && gEngfuncs.hudGetModelByIndex) {
				const model_t *model=gEngfuncs.hudGetModelByIndex(ent->curstate.weaponmodel);
				if(model){
					const char *base=strrchr(model->name,'/');
					base=base ? base+1 : model->name;
					if(!strncmp(base,"p_",2)) base+=2;
					char title[32];
					snprintf(title,sizeof(title),"%.*s",(int)strcspn(base,"."),base);
					QueueLabelPill(labels,labelCount,maxLabels,centerX,below,title,HUD_RGB(weaponRGB),r,g,b,charH);
				}
			}
		}
	}

	TriEnd();

	for( int i = 0; i < labelCount; ++i )
	{
		const PendingLabel &pl = labels[i];
		DrawUtils::DrawHudString( pl.x, pl.y, ScreenWidth, pl.text, pl.tr, pl.tg, pl.tb );
	}
}

#undef HUD_RGB
}
extern "C" void DLLEXPORT HUD_DrawLegacyESP(const float *eye)
{
    memcpy(LegacyHUD::g_eye,eye,sizeof(LegacyHUD::g_eye));
    unsigned char live[MAX_PLAYERS+1]={};
    int counts[11]={};
    LegacyHUD::DrawESP(live,MAX_PLAYERS,counts);
}

extern "C" void DLLEXPORT HUD_DrawOverlayV8(const float *eye,unsigned char *live,int capacity,int *counts)
{
    if(!eye || !live || !counts || capacity<=0) return;
    memcpy(LegacyHUD::g_eye,eye,sizeof(LegacyHUD::g_eye));
    LegacyHUD::DrawESP(live,capacity,counts);
}

extern "C" void DLLEXPORT HUD_DrawOverlayFrameV1(const float *eye,unsigned char *live,
	int capacity,int *counts,int frame,const unsigned char *teams)
{
	if(!eye || !live || !counts || !teams || capacity<=0 || !frame) return;
	memcpy(LegacyHUD::g_eye,eye,sizeof(LegacyHUD::g_eye));
	LegacyHUD::DrawESP(live,capacity,counts,frame,teams);
}

// One-based slots. A null confirmation array selects the native Xash rules.
extern "C" void DLLEXPORT HUD_DrawOverlayFrameV2(const float *eye,unsigned char *live,
	int capacity,int *counts,int frame,const unsigned char *teams,const unsigned char *confirmed)
{
	if(!eye || !live || !counts || !teams || capacity<=0 || !frame) return;
	memcpy(LegacyHUD::g_eye,eye,sizeof(LegacyHUD::g_eye));
	LegacyHUD::DrawESP(live,capacity,counts,frame,teams,confirmed);
}
