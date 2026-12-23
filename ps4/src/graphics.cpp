#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

#include <string>

#include "graphics.h"
#include "log.h"
#include "font_data.h"

Scene2D::Scene2D(int w, int h, int pixelDepth)
{
	this->width = w;
	this->height = h;
	this->depth = pixelDepth;
	this->frameBufferSize = this->width * this->height * this->depth;

	// 防御性置零：activeFrameBufferIdx 等成员若留垃圾值，DrawPixel 会拿它当下标
	// 越界访问 frameBuffers 并写野指针，进程在 ui_loop 首帧段错误崩溃（CE-34878-0）。
	this->video = 0;
	this->directMemOff = 0;
	this->directMemAllocationSize = 0;
	this->videoMemSP = 0;
	this->videoMem = NULL;
	this->frameBuffers = NULL;
	this->flipQueue = 0;
	this->frameBufferCount = 0;
	this->activeFrameBufferIdx = 0;
	memset(&this->attr, 0, sizeof(this->attr));
}

bool Scene2D::Init(size_t memSize, int numFrameBuffers)
{
	int rc;

	this->video = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, 0);
	this->videoMem = NULL;

	if (this->video < 0)
	{
		DEBUGLOG << "Failed to open a video out handle: " << std::string(strerror(errno));
		boot_log("[gfx] videoOutOpen fail rc=%d\n", this->video);
		return false;
	}

#ifdef GRAPHICS_USES_FONT
	// Load freetype
	rc = sceSysmoduleLoadModule((OrbisSysModule)0x009A);

	if (rc < 0)
	{
		DEBUGLOG << "Failed to load freetype: " << std::string(strerror(errno));
		boot_log("[gfx] load freetype fail rc=%d\n", rc);
		return false;
	}

	// Initialize freetype
	rc = FT_Init_FreeType(&this->ftLib);

	if (rc != 0)
	{
		DEBUGLOG << "Failed to initialize freetype: " << std::string(strerror(errno));
		boot_log("[gfx] FT_Init_FreeType fail rc=%d\n", rc);
		return false;
	}
#endif

	if(!initFlipQueue())
	{
		DEBUGLOG << "Failed to initialize flip queue: " << std::string(strerror(errno));
		boot_log("[gfx] initFlipQueue fail\n");
		return false;
	}

	if(!allocateVideoMem(memSize, 0x200000))
	{
		DEBUGLOG << "Failed to allocate video memory: " << std::string(strerror(errno));
		boot_log("[gfx] allocateVideoMem fail\n");
		return false;
	}

	if(!allocateFrameBuffers(numFrameBuffers))
	{
		DEBUGLOG << "Failed to allocate frame buffers: " << std::string(strerror(errno));
		boot_log("[gfx] allocateFrameBuffers fail\n");
		return false;
	}

	sceVideoOutSetFlipRate(this->video, 0);
	return true;
}

bool Scene2D::initFlipQueue()
{
	int rc = sceKernelCreateEqueue(&flipQueue, "homebrew flip queue");
	
	if(rc < 0)
		return false;
		
	sceVideoOutAddFlipEvent(flipQueue, this->video, 0);
	return true;
}

bool Scene2D::allocateFrameBuffers(int num)
{
	// Allocate frame buffers array
	this->frameBuffers = new char*[num];
	if (!this->frameBuffers) { boot_log("[gfx] frameBuffers new NULL\n"); return false; }

	// Set the display buffers
	for(int i = 0; i < num; i++)
		this->frameBuffers[i] = this->allocateDisplayMem(frameBufferSize);

	this->frameBufferCount = num;
	this->activeFrameBufferIdx = 0;

	// Set SRGB pixel format
	sceVideoOutSetBufferAttribute(&this->attr, 0x80000000, 1, 0, this->width, this->height, this->width);

	// Register the buffers to the video handle
	return (sceVideoOutRegisterBuffers(this->video, 0, (void **)this->frameBuffers, num, &this->attr) == 0);
}

char *Scene2D::allocateDisplayMem(size_t size)
{
	// Essentially just bump allocation
	char *allocatedPtr = (char *)videoMemSP;
	videoMemSP += size;

	return allocatedPtr;
}

bool Scene2D::allocateVideoMem(size_t size, int alignment)
{
	int rc;
	
	// Align the allocation size
	this->directMemAllocationSize = (size + alignment - 1) / alignment * alignment;
	
	// Allocate memory for display buffer
	rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), this->directMemAllocationSize, alignment, 3, &this->directMemOff);
	
	if(rc < 0)
	{
		this->directMemAllocationSize = 0;
		return false;
	}
	
	// Map the direct memory
	rc = sceKernelMapDirectMemory(&this->videoMem, this->directMemAllocationSize, 0x33, 0, this->directMemOff, alignment);
	
	if(rc < 0)
	{
		sceKernelReleaseDirectMemory(this->directMemOff, this->directMemAllocationSize);
		
		this->directMemOff = 0;
		this->directMemAllocationSize = 0;
		
		return false;
	}
	
	// Set the stack pointer to the beginning of the buffer
	this->videoMemSP = (uintptr_t)this->videoMem;
	return true;
}

void Scene2D::deallocateVideoMem()
{
	// Free the direct memory
	sceKernelReleaseDirectMemory(this->directMemOff, this->directMemAllocationSize);
	
	// Zero out meta data
	this->videoMem = 0;
	this->videoMemSP = 0;
	this->directMemOff = 0;
	this->directMemAllocationSize = 0;
	
	// Free the frame buffer array
	delete this->frameBuffers;
	this->frameBuffers = 0;
}

void Scene2D::SetActiveFrameBuffer(int index)
{
	this->activeFrameBufferIdx = index;
}

void Scene2D::SubmitFlip(int frameID)
{
	sceVideoOutSubmitFlip(this->video, this->activeFrameBufferIdx, ORBIS_VIDEO_OUT_FLIP_VSYNC, frameID);
}

void Scene2D::FrameWait(int frameID)
{
	OrbisKernelEvent evt;
	int count;
	
	// If the video handle is not initialized, bail out. This is mostly a failsafe, this should never happen.
	if(this->video == 0)
		return;
		
	for(;;)
	{
		OrbisVideoOutFlipStatus flipStatus;
		
		// Get the flip status and check the arg for the given frame ID
		sceVideoOutGetFlipStatus(video, &flipStatus);
		
		if(flipStatus.flipArg == frameID)
			break;
			
		// Wait on next flip event
		if(sceKernelWaitEqueue(this->flipQueue, &evt, 1, &count, 0) != 0)
			break;
	}
}

void Scene2D::FrameBufferSwap()
{
	// Swap the frame buffer for some perf
	this->activeFrameBufferIdx = (this->activeFrameBufferIdx + 1) % 2;
}

void Scene2D::FrameBufferClear()
{
	// 清屏用深蓝（与蓝底白字主题一致）
	Color blank = { 13, 27, 46 };
	FrameBufferFill(blank);
}

#ifdef GRAPHICS_USES_FONT
bool Scene2D::InitFont(FT_Face *face, int fontSize)
{
	int rc;

	// 从内嵌内存数据加载，不依赖 /app0 资产目录挂载。
	rc = FT_New_Memory_Face(this->ftLib, DL_FONT_DATA, DL_FONT_SIZE, 0, face);

	if(rc < 0)
		return false;

	rc = FT_Set_Pixel_Sizes(*face, 0, fontSize);

	if(rc < 0)
		return false;

	return true;
}
#endif

void Scene2D::FrameBufferFill(Color color)
{
	DrawRectangle(0, 0, this->width, this->height, color);
}

void Scene2D::DrawPixel(int x, int y, Color color)
{
	// 边界与索引保护：坐标越界直接丢弃；帧缓冲下标异常回退到 0，避免写野指针。
	if (x < 0 || y < 0 || x >= this->width || y >= this->height) return;
	int pixel = (y * this->width) + x;
	int idx = this->activeFrameBufferIdx;
	if (idx < 0 || idx >= this->frameBufferCount) idx = 0;
	if (!this->frameBuffers || !this->frameBuffers[idx]) return;

	// Encode to 24-bit color
	uint32_t encodedColor = 0x80000000 + (color.r << 16) + (color.g << 8) + color.b;

	// Draw to the frame buffer
	((uint32_t *)this->frameBuffers[idx])[pixel] = encodedColor;
}

void Scene2D::DrawRectangle(int x, int y, int w, int h, Color color)
{
	int xPos, yPos;
	
	// Draw row-by-row, column-by-column
	for(yPos = y; yPos < y + h; yPos++)
	{
		for(xPos = x; xPos < x + w; xPos++)
		{
			DrawPixel(xPos, yPos, color);
		}
	}
}

#ifdef GRAPHICS_USES_FONT
// 从 UTF-8 串的位置 i 解出一个 Unicode 码点，返回占用字节数。
static int utf8_next_cp(const char *s, int i, int n, FT_UInt32 *cp)
{
    unsigned char b = (unsigned char)s[i];
    if (b < 0x80) { *cp = b; return 1; }

    int len; FT_UInt32 v;
    if ((b & 0xE0) == 0xC0)      { len = 2; v = b & 0x1F; }
    else if ((b & 0xF0) == 0xE0) { len = 3; v = b & 0x0F; }
    else if ((b & 0xF8) == 0xF0) { len = 4; v = b & 0x07; }
    else { *cp = b; return 1; }

    if (i + len > n) { *cp = b; return 1; }
    for (int k = 1; k < len; ++k) {
        unsigned char c = (unsigned char)s[i + k];
        if ((c & 0xC0) != 0x80) { *cp = b; return 1; }
        v = (v << 6) | (c & 0x3F);
    }
    *cp = v;
    return len;
}

void Scene2D::DrawText(char *txt, FT_Face face, int startX, int startY, Color bgColor, Color fgColor)
{
    if (!txt || !face) return;
    int rc;
    int xOffset = 0;
    int yOffset = 0;

    int lineHeight = (int)(face->size->metrics.height >> 6);
    if (lineHeight <= 0) lineHeight = face->size->metrics.x_ppem ? (face->size->metrics.x_ppem * 12 / 10) : 24;

    FT_GlyphSlot slot = face->glyph;
    int n = (int)strlen(txt);

    for (int i = 0; i < n; )
    {
        FT_UInt32 cp;
        int step = utf8_next_cp(txt, i, n, &cp);
        i += step;

        if (cp == '\n')
        {
            xOffset = 0;
            yOffset += lineHeight;
            continue;
        }

        FT_UInt glyph_index = FT_Get_Char_Index(face, cp);

        rc = FT_Load_Glyph(face, glyph_index, FT_LOAD_DEFAULT | FT_LOAD_TARGET_NORMAL);
        if (rc) continue;

        rc = FT_Render_Glyph(slot, ft_render_mode_normal);
        if (rc) continue;

        FT_Int bmpPitch = slot->bitmap.pitch;
        FT_Int pitchAbs = bmpPitch < 0 ? -bmpPitch : bmpPitch;

        for (int yPos = 0; yPos < slot->bitmap.rows; yPos++)
        {
            int row = bmpPitch < 0 ? (slot->bitmap.rows - 1 - yPos) : yPos;
            for (int xPos = 0; xPos < slot->bitmap.width; xPos++)
            {
                uint8_t pixel = (uint8_t)slot->bitmap.buffer[(int)row * pitchAbs + xPos];

                int x = startX + xPos + xOffset + slot->bitmap_left;
                int y = startY + yPos + yOffset - slot->bitmap_top;

                if (x < 0 || y < 0 || x >= this->width || y >= this->height)
                    continue;

                // 按 alpha 在背景与前景之间正确合成，避免直接取前景色导致发糊。
                uint8_t a = pixel;
                uint8_t r = (uint8_t)((bgColor.r * (255 - a) + fgColor.r * a) / 255);
                uint8_t g = (uint8_t)((bgColor.g * (255 - a) + fgColor.g * a) / 255);
                uint8_t b = (uint8_t)((bgColor.b * (255 - a) + fgColor.b * a) / 255);

                Color finalColor = { r, g, b };
                this->DrawPixel(x, y, finalColor);
            }
        }

        xOffset += slot->advance.x >> 6;
    }
}
#endif

