#include "AppIconGenerator.h"
#include <gdiplus.h>
#include <algorithm>

#pragma comment(lib, "gdiplus.lib")

namespace wd {

HICON AppIconGenerator::CreateMicrophoneIcon(int sizePx, bool isRecording) {
    sizePx = (std::max)(16, sizePx);

    Gdiplus::Bitmap bmp(sizePx, sizePx, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&bmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));

        const float s = static_cast<float>(sizePx);
        const float pad = s * 0.06f;
        const float w = s - pad * 2.0f;
        const float r = s * 0.42f;

        Gdiplus::GraphicsPath bgPath;
        bgPath.AddArc(pad, pad, r, r, 180.0f, 90.0f);
        bgPath.AddArc(pad + w - r, pad, r, r, 270.0f, 90.0f);
        bgPath.AddArc(pad + w - r, pad + w - r, r, r, 0.0f, 90.0f);
        bgPath.AddArc(pad, pad + w - r, r, r, 90.0f, 90.0f);
        bgPath.CloseFigure();

        Gdiplus::Color c1 = isRecording ? Gdiplus::Color(255, 239, 68, 68) : Gdiplus::Color(255, 79, 70, 229);
        Gdiplus::Color c2 = isRecording ? Gdiplus::Color(255, 249, 115, 22) : Gdiplus::Color(255, 14, 165, 233);
        Gdiplus::LinearGradientBrush bgBrush(
            Gdiplus::PointF(0.0f, 0.0f),
            Gdiplus::PointF(s, s),
            c1, c2);
        g.FillPath(&bgBrush, &bgPath);

        // Microphone capsule
        Gdiplus::SolidBrush whiteBrush(Gdiplus::Color(255, 255, 255, 255));
        const float capW = s * 0.24f;
        const float capX = (s - capW) * 0.5f;
        const float capTop = s * 0.21f;
        const float capBot = s * 0.56f;

        Gdiplus::GraphicsPath micCap;
        micCap.AddArc(capX, capTop, capW, capW, 180.0f, 180.0f);
        micCap.AddArc(capX, capBot - capW, capW, capW, 0.0f, 180.0f);
        micCap.CloseFigure();
        g.FillPath(&whiteBrush, &micCap);

        // Microphone cradle & stem
        Gdiplus::Pen whitePen(Gdiplus::Color(255, 255, 255, 255), (std::max)(1.6f, s * 0.065f));
        whitePen.SetStartCap(Gdiplus::LineCapRound);
        whitePen.SetEndCap(Gdiplus::LineCapRound);

        const float arcW = s * 0.42f;
        const float arcH = s * 0.36f;
        g.DrawArc(&whitePen, (s - arcW) * 0.5f, s * 0.32f, arcW, arcH, 0.0f, 180.0f);
        g.DrawLine(&whitePen, s * 0.5f, s * 0.68f, s * 0.5f, s * 0.79f);
        g.DrawLine(&whitePen, s * 0.38f, s * 0.79f, s * 0.62f, s * 0.79f);
    }

    HICON hIcon = nullptr;
    bmp.GetHICON(&hIcon);
    return hIcon;
}

} // namespace wd
