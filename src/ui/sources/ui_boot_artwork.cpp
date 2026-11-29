#include "ui/boot/ui_boot_artwork.h"
#include "ui/boot/ui_boot_frames.h"
#include <string.h>

namespace UIBootArtwork
{
    void Prepare(Frame &frame, float elapsedSeconds, float closeProgress)
    {
        unsigned index=(unsigned)(elapsedSeconds*60+.5f);
        const unsigned introLast=IntroMs*60/1000;
        if (index>introLast) index=introLast;
        if (closeProgress>=1) index=FrameCount-1;
        else if (closeProgress>0) index=introLast+(unsigned)(closeProgress*(CloseMs*.06f)+.5f);
        frame.index=index;
    }

    // Every frame, including the held final emblem, uses the same vector source.
    static void DecodeRow(const Frame &frame, int y, uint16_t row[Width], bool swapped)
    {
        const uint8_t *p=FrameData+RowOffsets[frame.index*Height+y];
        int x=0;
        while (x<Width)
        {
            const unsigned control=*p++,count=(control&127)+1;
            if (control&128)
            {
                for (unsigned i=0;i<count;++i)
                {
                    const uint16_t color=Palette[*p++];
                    row[x++]=swapped ? (uint16_t)((color>>8)|(color<<8)) : color;
                }
            }
            else
            {
                uint16_t color=Palette[*p++];
                if (swapped) color=(uint16_t)((color>>8)|(color<<8));
                if (!color) { memset(row+x,0,count*sizeof(uint16_t));x+=count; }
                else for (unsigned i=0;i<count;++i) row[x++]=color;
            }
        }
    }

    void RenderRow(const Frame &frame,int y,uint16_t row[Width]) { DecodeRow(frame,y,row,false); }
    void RenderRowSwapped(const Frame &frame,int y,uint16_t row[Width]) { DecodeRow(frame,y,row,true); }
}
