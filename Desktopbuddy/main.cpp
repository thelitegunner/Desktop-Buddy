
// =====================================================================
// Desktop Buddy — a tiny animated creature that lives on your desktop.
// Enhanced Version: Physics, Eye-Tracking, Keyboard Hooks & Expressions.
// =====================================================================

// Commented out to expose COM interfaces needed by GDI+
// #define WIN32_LEAN_AND_MEAN 
#define NOMINMAX
#include <windows.h>
#include <algorithm>      // Must come before gdiplus.h (uses std::min/max)
#include <gdiplus.h>
#include <shellapi.h>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <vector>

// Link the standard Windows multimedia library
#pragma comment(lib, "Ole32.lib")

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(linker, "/SUBSYSTEM:WINDOWS")

using namespace Gdiplus;

// ---------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------
constexpr int   PET_SIZE = 100;     // Window canvas sizing
constexpr float WALK_SPEED = 55.0f;   // Regular pace
constexpr float RUN_SPEED = 160.0f;  // Runaway panic pace
constexpr float TICK_SECONDS = 0.033f;  // ~30 FPS frame updates
constexpr float GRAVITY = 1600.0f; // Falling down acceleration
constexpr float BOUNCE_ELASTICITY = 0.45f;   // Velocity preserved on bounce
constexpr UINT  TIMER_ID = 1;
constexpr UINT  WM_TRAYICON = WM_APP + 1;
constexpr UINT  ID_TRAY_EXIT = 1001;

// ---------------------------------------------------------------------
// Pet State Configuration
// ---------------------------------------------------------------------
enum class PetState { Idle, Walk, Drag, Happy, Fall, Dizzy, Hyper, Scared, Dance };

struct Pet
{
    float x = 0, y = 0;          // Position vectors
    float vx = 0, vy = 0;        // Kinematic velocities
    float lastX = 0, lastY = 0;  // Frame tracking for drag physics
    float targetX = 0;
    PetState state = PetState::Idle;
    float stateTimer = 0.0f;
    float blinkTimer = 2.0f;
    bool  eyesClosed = false;
    float legPhase = 0.0f;
    float animTimer = 0.0f;      // Multi-purpose animation loop timer
};

struct BeatTracker {
    float volumeHistory[45] = { 0 }; // Stores volume of the last 20 frames
    int historyIndex = 0;
    float beatTimer = 0.0f;
	int cooldownFrames = 0;
    bool isMusicPlaying = false;
};
BeatTracker g_musicDetector;

static Pet           g_pet;
static HWND          g_hwnd = nullptr;
static RECT          g_workArea = {};
static NOTIFYICONDATA g_nid = {};
static bool          g_dragging = false;
static POINT         g_dragOffset = {};
static POINT         g_dragStartCursor = {};

// Global interaction metrics
static HHOOK         g_kbdHook = nullptr;
static float         g_hypeMeter = 0.0f;

// ---------------------------------------------------------------------
// Input Hooks & Randomizer Helpers
// ---------------------------------------------------------------------
bool IsMusicBeatPlaying(float dt)
{
    static IAudioMeterInformation* meterInfo = nullptr;

    if (!meterInfo) {
        CoInitialize(NULL);
        IMMDeviceEnumerator* deviceEnumerator = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_INPROC_SERVER, __uuidof(IMMDeviceEnumerator), (LPVOID*)&deviceEnumerator))) {
            IMMDevice* defaultDevice = NULL;
            if (SUCCEEDED(deviceEnumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &defaultDevice))) {
                defaultDevice->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, NULL, (LPVOID*)&meterInfo);
                defaultDevice->Release();
            }
            deviceEnumerator->Release();
        }
    }

    if (!meterInfo) return false;

    // 1. Handle Cooldown Tick
    if (g_musicDetector.cooldownFrames > 0) {
        g_musicDetector.cooldownFrames--;
    }

    // 2. Sample current peak speaker volume
    float currentVolume = 0.0f;
    meterInfo->GetPeakValue(&currentVolume);

    // Save sample to history
    g_musicDetector.volumeHistory[g_musicDetector.historyIndex] = currentVolume;
    g_musicDetector.historyIndex = (g_musicDetector.historyIndex + 1) % 45;

    // 3. Analyze local window limits (Dynamic Range)
    float localMax = 0.0f;
    float localMin = 1.0f;
    for (int i = 0; i < 45; i++) {
        if (g_musicDetector.volumeHistory[i] > localMax) localMax = g_musicDetector.volumeHistory[i];
        if (g_musicDetector.volumeHistory[i] < localMin) localMin = g_musicDetector.volumeHistory[i];
    }

    float volumeRange = localMax - localMin;

    // Gate check: If the system is practically silent, don't trigger false positives
    if (localMax < 0.02f || volumeRange < 0.02f) {
        return false;
    }

    // 4. Calculate Adaptive Threshold
    // The current volume must cross into the top 15% of the local dynamic window range
    float adaptiveThreshold = localMin + (volumeRange * 0.85f);

    // 5. Rhythmic Edge Verification
    // Trigger a beat only if:
    // - Cooldown is finished
    // - We crossed the adaptive threshold
    // - Current volume is actively a local peak (within 4% of the max window)
    if (g_musicDetector.cooldownFrames == 0 &&
        currentVolume > adaptiveThreshold &&
        currentVolume >= localMax * 0.96f)
    {
        // Set a 230ms cooldown (approx 7 frames at 33ms loop intervals).
        // This stops back-to-back frame triggers but cleanly allows tempos up to ~260 BPM.
        g_musicDetector.cooldownFrames = 7;
        return true;
    }

    return false;
}
float RandRange(float lo, float hi)
{
    return lo + (hi - lo) * (static_cast<float>(rand()) / static_cast<float>(RAND_MAX));
}

void PickNewWalkTarget()
{
    float lo = static_cast<float>(g_workArea.left);
    float hi = static_cast<float>(g_workArea.right - PET_SIZE);
    if (hi <= lo) { g_pet.targetX = g_pet.x; return; }

    float t = RandRange(lo, hi);
    if (std::fabs(t - g_pet.x) < 80.0f)
        t = (g_pet.x < (lo + hi) / 2.0f) ? hi : lo;

    g_pet.targetX = t;
}

// Low-Level Keyboard Callback tracking user productivity/typing speeds
LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN))
    {
        g_hypeMeter = std::min(100.0f, g_hypeMeter + 5.0f); // Boost excitation per strike
    }
    return CallNextHookEx(g_kbdHook, nCode, wParam, lParam);
}

// ---------------------------------------------------------------------
// Update Loop Engine
// ---------------------------------------------------------------------
void UpdatePet(float dt)
{
    // Create a static modifier that handles instantaneous physical recoil
    static float g_dancePulse = 0.0f;

    // Slowly decay typing hype down over time
    g_hypeMeter = std::max(0.0f, g_hypeMeter - dt * 25.0f);

    bool hittingBeat = IsMusicBeatPlaying(dt);

    if (hittingBeat) {
        // Switch to Dance instead of Hyper!
        g_pet.state = PetState::Dance;
        g_pet.stateTimer = 1.2f; // Keep dancing for 1.2 seconds after the last beat drops
        g_dancePulse = 1.0f;     // Instant energetic recoil peak for the bass drop!
    }

    // Slowly decay typing hype down over time
    g_hypeMeter = std::max(0.0f, g_hypeMeter - dt * 25.0f);


    // Natural eye blink updates
    if (g_pet.state != PetState::Dizzy && g_pet.state != PetState::Scared && g_pet.state != PetState::Happy)
    {
        g_pet.blinkTimer -= dt;
        if (g_pet.blinkTimer <= 0.0f)
        {
            g_pet.eyesClosed = !g_pet.eyesClosed;
            g_pet.blinkTimer = g_pet.eyesClosed ? 0.12f : RandRange(2.0f, 5.0f);
        }
    }
    else
    {
        g_pet.eyesClosed = false;
    }

    // Proximity checking for mouse aversion
    POINT mousePos;
    GetCursorPos(&mousePos);
    float petCenterX = g_pet.x + PET_SIZE / 2.0f;
    float petCenterY = g_pet.y + PET_SIZE / 2.0f;
    float dx = mousePos.x - petCenterX;
    float dy = mousePos.y - petCenterY;
    float mDistance = std::sqrt(dx * dx + dy * dy);

    // Trigger Scared Runaway Behavior
    if (mDistance < 65.0f && (g_pet.state == PetState::Idle || g_pet.state == PetState::Walk))
    {
        g_pet.state = PetState::Scared;
        g_pet.stateTimer = RandRange(1.0f, 2.0f);
    }

    // Trigger Typing Hype Behavior
    if (g_hypeMeter > 60.0f && (g_pet.state == PetState::Idle || g_pet.state == PetState::Walk))
    {
        g_pet.state = PetState::Hyper;
    }

    // State Processing Engine
    switch (g_pet.state)
    {
    case PetState::Idle:
        g_pet.stateTimer -= dt;
        if (g_pet.stateTimer <= 0.0f)
        {
            PickNewWalkTarget();
            g_pet.state = PetState::Walk;
            g_pet.legPhase = 0.0f;
        }
        break;

    case PetState::Walk:
    {
        float dir = (g_pet.targetX > g_pet.x) ? 1.0f : -1.0f;
        g_pet.x += dir * WALK_SPEED * dt;
        g_pet.legPhase += dt * 12.0f;

        if (std::fabs(g_pet.targetX - g_pet.x) < 3.0f)
        {
            g_pet.x = g_pet.targetX;
            g_pet.state = PetState::Idle;
            g_pet.stateTimer = RandRange(1.5f, 4.0f);
        }
        break;
    }

    case PetState::Dance:
        g_pet.stateTimer -= dt;
        g_pet.animTimer += dt * 10.0f; // Ambient swaying tempo
        g_pet.legPhase += dt * 24.0f;  // Rapid foot tap cadence

        // Linear decay of the sharp beat pulse jump
        g_dancePulse = std::max(0.0f, g_dancePulse - dt * 4.5f);

        // --- THE DANCE FORMULA ---
        // 1. Continuous rhythmic squish-sway (std::abs(std::sin))
        // 2. A massive elastic upward hop directly multiplied by g_dancePulse when bass hits!
        g_pet.y = static_cast<float>(g_workArea.bottom - PET_SIZE)
            - (std::abs(std::sin(g_pet.animTimer)) * 6.0f)
            - (g_dancePulse * 22.0f);

        // Side-to-side groovy step shifting
        g_pet.x += std::sin(g_pet.animTimer) * 2.0f;
        g_pet.x = std::clamp(g_pet.x, static_cast<float>(g_workArea.left), static_cast<float>(g_workArea.right - PET_SIZE));

        if (g_pet.stateTimer <= 0.0f)
        {
            g_pet.y = static_cast<float>(g_workArea.bottom - PET_SIZE);
            g_pet.state = PetState::Idle;
            g_pet.stateTimer = RandRange(1.0f, 2.0f);
        }
        break;

    case PetState::Drag:
        // Calculate release speeds while being actively swung around by cursor
        g_pet.vx = (g_pet.x - g_pet.lastX) / dt;
        g_pet.vy = (g_pet.y - g_pet.lastY) / dt;
        g_pet.lastX = g_pet.x;
        g_pet.lastY = g_pet.y;
        break;

    case PetState::Fall:
    {
        g_pet.vy += GRAVITY * dt;
        g_pet.x += g_pet.vx * dt;
        g_pet.y += g_pet.vy * dt;

        float minX = static_cast<float>(g_workArea.left);
        float maxX = static_cast<float>(g_workArea.right - PET_SIZE);
        float floorY = static_cast<float>(g_workArea.bottom - PET_SIZE);

        // Canvas Wall Deflections
        if (g_pet.x < minX) { g_pet.x = minX; g_pet.vx = -g_pet.vx * BOUNCE_ELASTICITY; }
        if (g_pet.x > maxX) { g_pet.x = maxX; g_pet.vx = -g_pet.vx * BOUNCE_ELASTICITY; }

        // Floor Impact Checks
        if (g_pet.y >= floorY)
        {
            g_pet.y = floorY;
            if (g_pet.vy > 550.0f) // Hard crash landing triggers dizziness
            {
                g_pet.state = PetState::Dizzy;
                g_pet.stateTimer = 2.2f;
                g_pet.animTimer = 0.0f;
                g_pet.vx = 0; g_pet.vy = 0;
            }
            else if (std::fabs(g_pet.vx) > 30.0f) // Roll or slide to friction stop
            {
                g_pet.vy = 0;
                g_pet.vx *= 0.6f;
                if (std::fabs(g_pet.vx) < 10.0f) g_pet.state = PetState::Idle;
            }
            else // Safe drop setup
            {
                g_pet.state = PetState::Idle;
                g_pet.stateTimer = RandRange(1.0f, 2.0f);
                g_pet.vx = 0; g_pet.vy = 0;
            }
        }
        break;
    }

    case PetState::Dizzy:
        g_pet.stateTimer -= dt;
        g_pet.animTimer += dt * 16.0f; // Spin rate for cross eyes
        if (g_pet.stateTimer <= 0.0f)
        {
            g_pet.state = PetState::Idle;
            g_pet.stateTimer = RandRange(1.0f, 2.5f);
        }
        break;

    case PetState::Hyper:
        g_pet.animTimer += dt * 24.0f;
        g_pet.legPhase += dt * 30.0f;

        // Elastic rapid bounce mechanics
        g_pet.y = static_cast<float>(g_workArea.bottom - PET_SIZE) - std::abs(std::sin(g_pet.animTimer) * 12.0f);
        g_pet.x += RandRange(-3.0f, 3.0f); // Jittery excitement shifts
        g_pet.x = std::clamp(g_pet.x, static_cast<float>(g_workArea.left), static_cast<float>(g_workArea.right - PET_SIZE));
        g_pet.y = static_cast<float>(g_workArea.bottom - PET_SIZE) - std::abs(std::sin(g_pet.animTimer) * 12.0f);
        g_pet.x += RandRange(-3.0f, 3.0f);

        if (g_hypeMeter < 15.0f) // Cool down once typing falls off
        {
            g_pet.y = static_cast<float>(g_workArea.bottom - PET_SIZE);
            g_pet.state = PetState::Idle;
            g_pet.stateTimer = RandRange(1.0f, 2.0f);
        }
        break;

    case PetState::Scared:
    {
        g_pet.stateTimer -= dt;
        g_pet.legPhase += dt * 26.0f;

        // Determine run vector inverse to cursor location
        float runDir = (mousePos.x > petCenterX) ? -1.0f : 1.0f;
        g_pet.x += runDir * RUN_SPEED * dt;
        g_pet.x = std::clamp(g_pet.x, static_cast<float>(g_workArea.left), static_cast<float>(g_workArea.right - PET_SIZE));

        if (g_pet.stateTimer <= 0.0f || mDistance > 140.0f)
        {
            g_pet.state = PetState::Idle;
            g_pet.stateTimer = RandRange(1.0f, 2.5f);
        }
        break;
    }

    case PetState::Happy:
        g_pet.stateTimer -= dt;
        if (g_pet.stateTimer <= 0.0f)
        {
            g_pet.state = PetState::Idle;
            g_pet.stateTimer = RandRange(1.0f, 2.5f);
        }
        break;
    }
}

// ---------------------------------------------------------------------
// Graphic Rendering Layer
// ---------------------------------------------------------------------
void RenderPet()
{
    HDC hdcScreen = GetDC(nullptr);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = PET_SIZE;
    bmi.bmiHeader.biHeight = -PET_SIZE;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* pBits = nullptr;
    HBITMAP hBitmap = CreateDIBSection(hdcScreen, &bmi, DIB_RGB_COLORS, &pBits, nullptr, 0);
    HDC hdcMem = CreateCompatibleDC(hdcScreen);
    HBITMAP hOldBmp = static_cast<HBITMAP>(SelectObject(hdcMem, hBitmap));

    {
        Bitmap gdiBmp(PET_SIZE, PET_SIZE, PET_SIZE * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(pBits));
        Graphics g(&gdiBmp);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.Clear(Color(0, 0, 0, 0));

        // Dynamic coloration states
        Color bodyColor = Color(255, 255, 178, 102); // Regular Soft Amber
        if (g_pet.state == PetState::Happy) bodyColor = Color(255, 255, 210, 80);
        if (g_pet.state == PetState::Hyper) bodyColor = Color(255, 255, 150, 0);   // Neon Gold
        if (g_pet.state == PetState::Scared) bodyColor = Color(255, 210, 230, 240); // Shivering Pale Blue
        if (g_pet.state == PetState::Dizzy) bodyColor = Color(255, 190, 215, 160);  // Unwell Green Tint
        if (g_pet.state == PetState::Dance) bodyColor = Color(255, 230, 70, 210);

        SolidBrush bodyBrush(bodyColor);
        SolidBrush shadowBrush(Color(40, 0, 0, 0));
        SolidBrush whiteBrush(Color(255, 255, 255, 255));
        SolidBrush blackBrush(Color(255, 40, 30, 20));
        Pen        mouthPen(Color(255, 60, 45, 35), 2.0f);

        float cx = PET_SIZE / 2.0f;
        float bodyRadius = (g_pet.state == PetState::Drag) ? 26.0f : 28.0f;
        float squishY = (g_pet.state == PetState::Drag) ? 0.85f : 1.0f;
        float bodyTop = PET_SIZE - 20.0f - bodyRadius * 2.0f * squishY;

        // Render ambient floor drop-shadow (Skip if high in sky boundaries)
        float floorY = static_cast<float>(g_workArea.bottom - PET_SIZE);
        float altFactor = std::max(0.0f, 1.0f - ((floorY - g_pet.y) / 250.0f));
        g.FillEllipse(&shadowBrush, cx - 22.0f * altFactor, PET_SIZE - 14.0f, 44.0f * altFactor, 10.0f * altFactor);

        // Animated footing cycles
        bool legMoving = (g_pet.state == PetState::Walk || g_pet.state == PetState::Scared || g_pet.state == PetState::Hyper);
        float legOffset = legMoving ? std::sin(g_pet.legPhase) * 5.0f : 0.0f;
        g.FillEllipse(&bodyBrush, cx - 20.0f, PET_SIZE - 22.0f - std::max(0.0f, legOffset), 16.0f, 14.0f);
        g.FillEllipse(&bodyBrush, cx + 4.0f, PET_SIZE - 22.0f - std::max(0.0f, -legOffset), 16.0f, 14.0f);

        // Outer features (Ears & Body massing)
        g.FillEllipse(&bodyBrush, cx - bodyRadius * 0.7f, bodyTop - 6.0f, 14.0f, 16.0f);
        g.FillEllipse(&bodyBrush, cx + bodyRadius * 0.7f - 14.0f, bodyTop - 6.0f, 14.0f, 16.0f);
        g.FillEllipse(&bodyBrush, cx - bodyRadius, bodyTop, bodyRadius * 2.0f, bodyRadius * 2.0f * squishY);

        // Dynamic Look-Vector calculations for general eye-tracking state configurations
        POINT mousePos;
        GetCursorPos(&mousePos);
        float eyeY = bodyTop + bodyRadius * squishY * 0.75f;

        for (int side = -1; side <= 1; side += 2)
        {
            float eyeX = cx + side * 10.0f;

            if (g_pet.eyesClosed)
            {
                Pen blinkPen(Color(255, 60, 45, 35), 2.0f);
                g.DrawLine(&blinkPen, eyeX - 5.0f, eyeY, eyeX + 5.0f, eyeY);
            }
            else if (g_pet.state == PetState::Happy)
            {
                Pen happyPen(Color(255, 60, 45, 35), 2.5f);
                g.DrawArc(&happyPen, eyeX - 6.0f, eyeY - 4.0f, 12.0f, 12.0f, 200.0f, 140.0f);
            }
            else if (g_pet.state == PetState::Dizzy)
            {
                // Spinning cross-marks (X X)
                Pen dizzyPen(Color(255, 60, 45, 35), 2.0f);
                g.DrawLine(&dizzyPen, eyeX - 4, eyeY - 4, eyeX + 4, eyeY + 4);
                g.DrawLine(&dizzyPen, eyeX + 4, eyeY - 4, eyeX - 4, eyeY + 4);
            }
            else if (g_pet.state == PetState::Scared)
            {
                // Wide open anxious pupils
                g.FillEllipse(&whiteBrush, eyeX - 7.0f, eyeY - 8.0f, 14.0f, 16.0f);
                float shakeX = RandRange(-1.0f, 1.0f);
                float shakeY = RandRange(-1.0f, 1.0f);
                g.FillEllipse(&blackBrush, eyeX - 1.5f + shakeX, eyeY - 1.5f + shakeY, 3.0f, 3.0f);
            }
            else if (g_pet.state == PetState::Dance)
            {
                // Sweet musical closed-eye joy arcs
                Pen dancePen(Color(255, 60, 45, 35), 2.5f);
                g.DrawArc(&dancePen, eyeX - 6.0f, eyeY - 2.0f, 12.0f, 10.0f, 200.0f, 140.0f);
            }
            else
            {
                // Interactive Tracking Mode: target vector relative calculation
                float globalEyeScreenX = g_pet.x + eyeX;
                float globalEyeScreenY = g_pet.y + eyeY;
                float targetDx = static_cast<float>(mousePos.x) - globalEyeScreenX;
                float targetDy = static_cast<float>(mousePos.y) - globalEyeScreenY;
                float targetDist = std::sqrt(targetDx * targetDx + targetDy * targetDy);

                float pupilShiftX = 0.0f;
                float pupilShiftY = 0.0f;
                if (targetDist > 0.1f)
                {
                    float maxLimit = 3.5f;
                    float factor = std::min(maxLimit, targetDist * 0.07f) / targetDist;
                    pupilShiftX = targetDx * factor;
                    pupilShiftY = targetDy * factor;
                }

                g.FillEllipse(&whiteBrush, eyeX - 6.0f, eyeY - 7.0f, 12.0f, 14.0f);
                g.FillEllipse(&blackBrush, eyeX - 2.5f + pupilShiftX, eyeY - 3.0f + pupilShiftY, 6.0f, 7.0f);
            }
        }

        // Adaptive Mouth Formations
        if (g_pet.state == PetState::Happy)
            g.DrawArc(&mouthPen, cx - 8.0f, eyeY + 6.0f, 16.0f, 10.0f, 0.0f, 180.0f);
        else if (g_pet.state == PetState::Hyper)
            g.FillEllipse(&blackBrush, cx - 4.0f, eyeY + 6.0f, 8.0f, 8.0f); // Excited open mouth
        else if (g_pet.state == PetState::Scared)
            g.DrawEllipse(&mouthPen, cx - 3.0f, eyeY + 7.0f, 6.0f, 5.0f);   // Tiny panicked "o"
        else if (g_pet.state == PetState::Dizzy)
            g.DrawLine(&mouthPen, cx - 6.0f, eyeY + 8.0f, cx + 6.0f, eyeY + 8.0f); // Flat dazed look
        else if (g_pet.state == PetState::Dance)
            g.DrawArc(&mouthPen, cx - 6.0f, eyeY + 5.0f, 12.0f, 8.0f, 0.0f, 180.0f); // Cheerful rhythm smile
        else
            g.DrawArc(&mouthPen, cx - 5.0f, eyeY + 8.0f, 10.0f, 6.0f, 0.0f, 180.0f);
    }

    POINT  ptSrc = { 0, 0 };
    SIZE   size = { PET_SIZE, PET_SIZE };
    POINT  ptDst = { static_cast<LONG>(g_pet.x), static_cast<LONG>(g_pet.y) };
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };

    UpdateLayeredWindow(g_hwnd, hdcScreen, &ptDst, &size, hdcMem, &ptSrc, 0, &blend, ULW_ALPHA);

    SelectObject(hdcMem, hOldBmp);
    DeleteObject(hBitmap);
    DeleteDC(hdcMem);
    ReleaseDC(nullptr, hdcScreen);
}

// ---------------------------------------------------------------------
// System Tray Interface 
// ---------------------------------------------------------------------
void AddTrayIcon(HWND hwnd)
{
    g_nid.cbSize = sizeof(NOTIFYICONDATA);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    lstrcpy(g_nid.szTip, L"Desktop Buddy");
    Shell_NotifyIcon(NIM_ADD, &g_nid);
}

void ShowExitMenu(HWND hwnd)
{
    POINT pt;
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenu(menu, MF_STRING, ID_TRAY_EXIT, L"Exit Desktop Buddy");

    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

// ---------------------------------------------------------------------
// Window Processing Routing Window Proc
// ---------------------------------------------------------------------
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_TIMER:
        UpdatePet(TICK_SECONDS);
        RenderPet();
        return 0;

    case WM_LBUTTONDOWN:
    {
        SetCapture(hwnd);
        g_dragging = true;
        GetCursorPos(&g_dragStartCursor);
        g_dragOffset.x = g_dragStartCursor.x - static_cast<int>(g_pet.x);
        g_dragOffset.y = g_dragStartCursor.y - static_cast<int>(g_pet.y);
        g_pet.state = PetState::Drag;
        g_pet.lastX = g_pet.x;
        g_pet.lastY = g_pet.y;
        return 0;
    }

    case WM_MOUSEMOVE:
        if (g_dragging)
        {
            POINT cur;
            GetCursorPos(&cur);
            g_pet.x = static_cast<float>(cur.x - g_dragOffset.x);
            g_pet.y = static_cast<float>(cur.y - g_dragOffset.y);
            RenderPet();
        }
        return 0;

    case WM_LBUTTONUP:
        if (g_dragging)
        {
            g_dragging = false;
            ReleaseCapture();

            POINT cur;
            GetCursorPos(&cur);
            float dist = std::sqrt(
                std::pow(static_cast<float>(cur.x - g_dragStartCursor.x), 2.0f) +
                std::pow(static_cast<float>(cur.y - g_dragStartCursor.y), 2.0f));

            if (dist < 5.0f) // Soft Click trigger
            {
                g_pet.state = PetState::Happy;
                g_pet.stateTimer = 1.2f;
                g_pet.vx = 0; g_pet.vy = 0;
            }
            else // Tossed / Dropped into gravity kinematics state
            {
                g_pet.state = PetState::Fall;
            }
        }
        return 0;

    case WM_RBUTTONUP:
        ShowExitMenu(hwnd);
        return 0;

    case WM_TRAYICON:
        if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_LBUTTONUP)
            ShowExitMenu(hwnd);
        return 0;

    case WM_COMMAND:
        if (LOWORD(wParam) == ID_TRAY_EXIT)
            DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, TIMER_ID);
        Shell_NotifyIcon(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------
// Primary Runtime Hook Entry Point
// ---------------------------------------------------------------------
int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int)
{
    srand(static_cast<unsigned>(time(nullptr)));

    ULONG_PTR gdiplusToken;
    GdiplusStartupInput gdiplusStartupInput;
    GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, nullptr);

    const wchar_t* className = L"DesktopBuddyClass";
    WNDCLASSEX wc = {};
    wc.cbSize = sizeof(WNDCLASSEX);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = className;
    RegisterClassEx(&wc);

    SystemParametersInfo(SPI_GETWORKAREA, 0, &g_workArea, 0);
    g_pet.x = static_cast<float>((g_workArea.left + g_workArea.right) / 2 - PET_SIZE / 2);
    g_pet.y = static_cast<float>(g_workArea.bottom - PET_SIZE);
    g_pet.targetX = g_pet.x;
    g_pet.stateTimer = RandRange(1.0f, 3.0f);

    g_hwnd = CreateWindowEx(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        className, L"Desktop Buddy", WS_POPUP,
        static_cast<int>(g_pet.x), static_cast<int>(g_pet.y), PET_SIZE, PET_SIZE,
        nullptr, nullptr, hInstance, nullptr);

    ShowWindow(g_hwnd, SW_SHOW);
    AddTrayIcon(g_hwnd);
    RenderPet();

    // Setup regular frame processing ticks
    SetTimer(g_hwnd, TIMER_ID, static_cast<UINT>(TICK_SECONDS * 1000), nullptr);

    // Initialize Global Low-Level Keyboard Hooks for Hype Mode mechanics
    g_kbdHook = SetWindowsHookEx(WH_KEYBOARD_LL, LowLevelKeyboardProc, hInstance, 0);

    MSG msg;
    while (GetMessage(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    // Critical Cleanup routines
    if (g_kbdHook) UnhookWindowsHookEx(g_kbdHook);
    GdiplusShutdown(gdiplusToken);

    return static_cast<int>(msg.wParam);
}