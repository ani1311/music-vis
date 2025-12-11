#include "raylib.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#include "meow_fft.h"

#define SAMPLES 16384
#define FFT_SIZE 16384
#define SAMPLE_RATE 44100

// History settings for time-based graph
#define MAX_HISTORY_LENGTH 600  // Maximum time slices we can store
#define DEFAULT_HISTORY_LENGTH 100  // Default ~5 seconds at 20 slices/sec
#define NUM_NOTES 36        // 3 octaves (C3 to B5)
#define TOP_NOTES 1         // Track top note per time slice

// Note stability settings
#define NOTE_HOLD_FRAMES 8  // Must see new note for this many frames before switching
#define NOTE_CONFIRM_THRESHOLD 0.6f  // New note must appear 60% of hold frames

static float samples[SAMPLES] = {0};
static volatile int idx = 0;
static ma_device mic;
static float spectrum[FFT_SIZE / 2] = {0};

// History buffer: stores note indices for top notes at each time slice
// -1 means no note detected
static int noteHistory[MAX_HISTORY_LENGTH][TOP_NOTES];
static float noteStrength[MAX_HISTORY_LENGTH][TOP_NOTES];  // Store magnitude for color intensity
static int historyIdx = 0;
static int historyLength = DEFAULT_HISTORY_LENGTH;  // Current display length (adjustable)
static int baseNoteOffset = 0;  // Starting note at bottom of Y-axis (0=C, 1=C#, etc.)

// Note stability tracking
static int currentStableNote = -1;  // The currently displayed stable note
static int candidateNote = -1;      // A new note being considered
static int candidateCount = 0;      // How many frames we've seen the candidate
static int noteBuffer[NOTE_HOLD_FRAMES];  // Circular buffer of recent detected notes
static int noteBufferIdx = 0;

// Note names for display
static const char* noteNames[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

// Base octave for our range (C3 = note index 0)
#define BASE_OCTAVE 3

// Convert frequency to note index (0-35 for C3 to B5)
// Returns -1 if outside range
static int freqToNoteIndex(float freq) {
    if (freq < 100.0f || freq > 1000.0f) return -1;
    
    // A4 = 440Hz, semitones from A4
    float semitones = 12.0f * log2f(freq / 440.0f);
    int midiNote = (int)roundf(semitones) + 69;  // MIDI note number (A4 = 69)
    
    // C3 = MIDI 48, B5 = MIDI 83
    int noteIdx = midiNote - 48;
    if (noteIdx < 0 || noteIdx >= NUM_NOTES) return -1;
    return noteIdx;
}

// Get note name from index
static void noteIndexToName(int noteIdx, char* noteStr, int strSize) {
    if (noteIdx < 0 || noteIdx >= NUM_NOTES) {
        snprintf(noteStr, strSize, "---");
        return;
    }
    int noteInOctave = noteIdx % 12;
    int octave = BASE_OCTAVE + noteIdx / 12;
    snprintf(noteStr, strSize, "%s%d", noteNames[noteInOctave], octave);
}

static void OnCapture(ma_device *dev, void *out, const void *in, ma_uint32 frames)
{
    (void)dev; (void)out;
    float *input = (float *)in;
    for (ma_uint32 i = 0; i < frames; i++)
        samples[idx++ % SAMPLES] = input[i];
}

int main(void)
{
    InitWindow(1200, 700, "Note Timeline Visualizer");
    SetTargetFPS(60);

    // Initialize history buffer
    for (int i = 0; i < MAX_HISTORY_LENGTH; i++) {
        for (int j = 0; j < TOP_NOTES; j++) {
            noteHistory[i][j] = -1;
            noteStrength[i][j] = 0.0f;
        }
    }

    // Setup mic
    ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
    cfg.capture.format = ma_format_f32;
    cfg.capture.channels = 1;
    cfg.sampleRate = SAMPLE_RATE;
    cfg.dataCallback = OnCapture;
    
    ma_result result = ma_device_init(NULL, &cfg, &mic);
    if (result != MA_SUCCESS) {
        TraceLog(LOG_ERROR, "Failed to initialize capture device: %d", result);
    }
    
    result = ma_device_start(&mic);
    if (result != MA_SUCCESS) {
        TraceLog(LOG_ERROR, "Failed to start capture device: %d", result);
    }

    // Setup FFT
    size_t workset_bytes = meow_fft_generate_workset_real(FFT_SIZE, NULL);
    struct Meow_FFT_Workset_Real *fft_workset = (struct Meow_FFT_Workset_Real *)malloc(workset_bytes);
    meow_fft_generate_workset_real(FFT_SIZE, fft_workset);

    float *fft_in = (float *)malloc(FFT_SIZE * sizeof(float));
    Meow_FFT_Complex *fft_out = (Meow_FFT_Complex *)malloc(FFT_SIZE * sizeof(Meow_FFT_Complex));

    // Frame counter for controlling history update rate
    int frameCount = 0;
    const int framesPerSlice = 6;  // Update history every N frames (~10 slices/sec at 60fps)

    // Initialize note buffer
    for (int i = 0; i < NOTE_HOLD_FRAMES; i++) {
        noteBuffer[i] = -1;
    }

    while (!WindowShouldClose())
    {
        frameCount++;

        // Copy samples with Hann window
        int start = (idx - FFT_SIZE + SAMPLES) % SAMPLES;
        for (int i = 0; i < FFT_SIZE; i++) {
            float window = 0.5f * (1.0f - cosf(2.0f * PI * i / (FFT_SIZE - 1)));
            fft_in[i] = samples[(start + i) % SAMPLES] * window;
        }

        // Run FFT
        meow_fft_real(fft_workset, fft_in, fft_out);

        // Calculate magnitude spectrum with smoothing
        // Apply noise gate - ignore values below threshold
        const float noiseThreshold = 2.0f;  // Adjust this to filter more/less ambient noise
        for (int i = 0; i < FFT_SIZE / 2; i++) {
            float mag = sqrtf(fft_out[i].r * fft_out[i].r + fft_out[i].j * fft_out[i].j);
            // Apply noise gate: if below threshold, treat as zero
            if (mag < noiseThreshold) mag = 0.0f;
            spectrum[i] = spectrum[i] * 0.7f + mag * 0.3f;
            // Also decay towards zero faster when quiet
            if (spectrum[i] < noiseThreshold * 0.5f) spectrum[i] *= 0.8f;
        }

        // Find top 3 notes
        const int noteMinBin = (int)(130.0f * FFT_SIZE / SAMPLE_RATE);  // C3 ~130Hz
        const int noteMaxBin = (int)(1000.0f * FFT_SIZE / SAMPLE_RATE); // B5 ~988Hz
        
        typedef struct { int bin; float mag; } Peak;
        Peak top3[3] = {{-1, 0}, {-1, 0}, {-1, 0}};
        
        const float peakThreshold = noiseThreshold * 2.0f;
        for (int i = noteMinBin + 2; i < noteMaxBin - 2; i++) {
            if (spectrum[i] > spectrum[i-1] && spectrum[i] > spectrum[i+1] &&
                spectrum[i] > spectrum[i-2] && spectrum[i] > spectrum[i+2] &&
                spectrum[i] > peakThreshold) {
                
                float freq = (float)i * SAMPLE_RATE / FFT_SIZE;
                float weight = logf(freq / 100.0f);
                float weightedMag = spectrum[i] * weight;
                
                if (weightedMag > top3[2].mag) {
                    top3[2].bin = i;
                    top3[2].mag = weightedMag;
                    if (top3[2].mag > top3[1].mag) {
                        Peak tmp = top3[1]; top3[1] = top3[2]; top3[2] = tmp;
                    }
                    if (top3[1].mag > top3[0].mag) {
                        Peak tmp = top3[0]; top3[0] = top3[1]; top3[1] = tmp;
                    }
                }
            }
        }

        // Determine the raw detected note
        int rawDetectedNote = -1;
        if (top3[0].bin >= 0 && top3[0].mag > peakThreshold) {
            float freq = (float)top3[0].bin * SAMPLE_RATE / FFT_SIZE;
            rawDetectedNote = freqToNoteIndex(freq);
        }

        // Add to note buffer for stability tracking
        noteBuffer[noteBufferIdx] = rawDetectedNote;
        noteBufferIdx = (noteBufferIdx + 1) % NOTE_HOLD_FRAMES;

        // Count occurrences of each note in the buffer
        int noteCounts[NUM_NOTES + 1] = {0};  // +1 for -1 (no note)
        for (int i = 0; i < NOTE_HOLD_FRAMES; i++) {
            int n = noteBuffer[i];
            if (n >= 0 && n < NUM_NOTES) {
                noteCounts[n]++;
            } else {
                noteCounts[NUM_NOTES]++;  // Count "no note" in last slot
            }
        }

        // Find the most common note in the buffer
        int mostCommonNote = -1;
        int maxCount = 0;
        for (int i = 0; i < NUM_NOTES; i++) {
            if (noteCounts[i] > maxCount) {
                maxCount = noteCounts[i];
                mostCommonNote = i;
            }
        }

        // Only switch to new note if it appears frequently enough
        int stableNote = currentStableNote;
        if (mostCommonNote >= 0 && maxCount >= (int)(NOTE_HOLD_FRAMES * NOTE_CONFIRM_THRESHOLD)) {
            stableNote = mostCommonNote;
        } else if (noteCounts[NUM_NOTES] >= (int)(NOTE_HOLD_FRAMES * NOTE_CONFIRM_THRESHOLD)) {
            // Silence detected consistently
            stableNote = -1;
        }
        // Otherwise keep the current stable note (hysteresis)
        currentStableNote = stableNote;

        // Update history buffer periodically
        if (frameCount % framesPerSlice == 0) {
            // Find max magnitude for normalization
            float maxMag = 0.0001f;
            for (int i = 0; i < 3; i++) {
                if (top3[i].mag > maxMag) maxMag = top3[i].mag;
            }

            // Use the stable note for history
            noteHistory[historyIdx][0] = currentStableNote;
            noteStrength[historyIdx][0] = (currentStableNote >= 0) ? 1.0f : 0.0f;
            historyIdx = (historyIdx + 1) % MAX_HISTORY_LENGTH;
        }

        BeginDrawing();
        ClearBackground(BLACK);

        // Keyboard controls
        // Left/Right: adjust time window (X-axis)
        if (IsKeyPressed(KEY_RIGHT)) {
            historyLength += 20;
            if (historyLength > MAX_HISTORY_LENGTH) historyLength = MAX_HISTORY_LENGTH;
        }
        if (IsKeyPressed(KEY_LEFT)) {
            historyLength -= 20;
            if (historyLength < 20) historyLength = 20;
        }
        // Up/Down: adjust base note (Y-axis starting note)
        if (IsKeyPressed(KEY_UP)) {
            baseNoteOffset = (baseNoteOffset + 1) % 12;
        }
        if (IsKeyPressed(KEY_DOWN)) {
            baseNoteOffset = (baseNoteOffset - 1 + 12) % 12;
        }

        int w = GetScreenWidth(), h = GetScreenHeight();
        
        // Chart area
        const int leftMargin = 60;
        const int bottomMargin = 50;
        const int topMargin = 60;
        const int rightMargin = 150;
        
        int chartWidth = w - leftMargin - rightMargin;
        int chartHeight = h - topMargin - bottomMargin;
        
        // Draw title
        DrawText("NOTE TIMELINE", w / 2 - 100, 15, 24, WHITE);
        
        // Draw Y-axis (notes)
        DrawLine(leftMargin, topMargin, leftMargin, h - bottomMargin, WHITE);
        DrawText("Note", 10, topMargin - 20, 14, WHITE);
        
        // Draw note labels on Y-axis (show each note name, starting from baseNoteOffset)
        for (int i = 0; i < 12; i++) {
            int noteIdx = (baseNoteOffset + i) % 12;
            float noteCenter = (float)i + 0.5f;
            int y = h - bottomMargin - (int)(noteCenter / 12.0f * chartHeight);
            DrawLine(leftMargin - 5, y, leftMargin, y, WHITE);
            DrawText(noteNames[noteIdx], 20, y - 6, 12, GRAY);
        }
        
        // Draw X-axis (time)
        DrawLine(leftMargin, h - bottomMargin, leftMargin + chartWidth, h - bottomMargin, WHITE);
        DrawText("Time (newer ->)", leftMargin + chartWidth / 2 - 50, h - 20, 14, WHITE);
        
        // Draw grid lines (12 notes only, collapsed by octave)
        for (int i = 0; i < 12; i++) {
            int y = h - bottomMargin - (int)((float)(i + 0.5f) / 12.0f * chartHeight);
            DrawLine(leftMargin, y, leftMargin + chartWidth, y, (Color){40, 40, 40, 255});
        }
        
        // Draw the note timeline
        float cellWidth = (float)chartWidth / historyLength;
        float cellHeight = (float)chartHeight / 12;  // 12 notes per octave
        
        // Color for top note
        Color noteColor = (Color){255, 100, 100, 255};  // Red for top note
        
        for (int t = 0; t < historyLength; t++) {
            // Calculate which history index to read (offset from current position)
            int histIdx = (historyIdx - historyLength + t + MAX_HISTORY_LENGTH) % MAX_HISTORY_LENGTH;
            int x = leftMargin + (int)(t * cellWidth);
            
            int noteIdx = noteHistory[histIdx][0];
            if (noteIdx >= 0 && noteIdx < NUM_NOTES) {
                // Collapse to single octave (0-11) and apply base offset
                int noteInOctave = noteIdx % 12;
                int displayPos = (noteInOctave - baseNoteOffset + 12) % 12;
                int y = h - bottomMargin - (int)((displayPos + 1) * cellHeight);
                
                // Fade color based on position (older = more faded)
                float fade = (float)t / historyLength;
                float strength = noteStrength[histIdx][0];
                Color c = noteColor;
                c.a = (unsigned char)(100 + 155 * fade * strength);
                
                // Draw cell
                DrawRectangle(x, y, (int)cellWidth + 1, (int)cellHeight, c);
            }
        }
        
        // Draw current note on the side (using stable note)
        int notesX = w - rightMargin + 10;
        DrawText("CURRENT:", notesX, topMargin, 18, WHITE);
        
        if (currentStableNote >= 0) {
            // Show just the note name without octave
            int noteInOctave = currentStableNote % 12;
            DrawRectangle(notesX - 5, topMargin + 30, 130, 40, noteColor);
            DrawText(noteNames[noteInOctave], notesX + 35, topMargin + 40, 28, BLACK);
        } else {
            DrawText("---", notesX + 35, topMargin + 40, 28, GRAY);
        }

        // Display time window info and controls
        float timeWindowSec = (float)historyLength * framesPerSlice / 60.0f;
        DrawText(TextFormat("Window: %.1fs", timeWindowSec), notesX, topMargin + 100, 16, WHITE);
        DrawText(TextFormat("Base: %s", noteNames[baseNoteOffset]), notesX, topMargin + 120, 16, WHITE);
        DrawText("[LEFT/RIGHT] time", notesX, topMargin + 150, 12, GRAY);
        DrawText("[UP/DOWN] base note", notesX, topMargin + 166, 12, GRAY);

        EndDrawing();
    }

    free(fft_out);
    free(fft_in);
    free(fft_workset);
    ma_device_uninit(&mic);
    CloseWindow();
    return 0;
}
