// VMTraversalFix.asi - Valor Mortis traversal / texture streaming / frametime helper.
//
// Loaded by Ultimate ASI Loader (winmm.dll). Designed to live next to SCSKiller:
//   * it does NOT touch D3D12, DXGI, NVAPI, Streamline or FidelityFX (SCSKiller owns those);
//   * it does NOT change PSO / shader-cache cvars (SCSKiller's recorder depends on them).
//
// What it does:
//   1. Pak pre-warming: learns which 2 MB blocks of the IoStore containers (.ucas) the game
//      reads during play ("trails"), and on later runs reads them ahead of time into the
//      Windows file cache at low I/O priority, both at startup and predictively while you
//      move (when the game touches block A, the blocks that followed A last time are warmed).
//   2. Strips FILE_FLAG_NO_BUFFERING from the game's pak opens so those reads can be
//      served from the warmed cache (otherwise Windows bypasses the cache).
//   3. Writes a managed block of streaming / GC / texture-streaming cvars into the user
//      Engine.ini before the engine reads its config.
//   4. Frametime: disables Windows power throttling (EcoQoS) for the game, requests
//      0.5 ms timer resolution and raises the process priority to Above Normal.
//
// Everything is configurable in VMTraversalFix.ini, and logged in VMTraversalFix.log.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <winioctl.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <wchar.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <deque>
#include <algorithm>

// ---------------------------------------------------------------------------------------
// Basics
// ---------------------------------------------------------------------------------------

static const wchar_t* kVersion = L"1.1.5 (build 1.28.0)";
static int g_vramOverrideMB;
static wchar_t g_dir[MAX_PATH];          // folder of this .asi
static wchar_t g_gameRoot[MAX_PATH];     // ...\Valor Mortis\ValorMortis
static HMODULE g_self;
static CRITICAL_SECTION g_logLock;
static FILE* g_log;
static LARGE_INTEGER g_qpf, g_qpc0;

static double Now() {
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return double(t.QuadPart - g_qpc0.QuadPart) / double(g_qpf.QuadPart);
}

static void Log(const wchar_t* fmt, ...) {
    if (!g_log) return;
    EnterCriticalSection(&g_logLock);
    fwprintf(g_log, L"[%9.2fs] ", Now());
    va_list ap; va_start(ap, fmt); vfwprintf(g_log, fmt, ap); va_end(ap);
    fputwc(L'\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_logLock);
}

static std::wstring PathJoin(const wchar_t* a, const wchar_t* b) {
    std::wstring s(a);
    if (!s.empty() && s.back() != L'\\') s += L'\\';
    return s + b;
}

static bool EndsWithI(const std::wstring& s, const wchar_t* suf) {
    size_t n = wcslen(suf);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, suf) == 0;
}

// ---------------------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------------------

struct Config {
    // pak warming
    int  Prewarm = 1;
    int  PrewarmAuto = 1;           // 1.1: size the preload from this PC (RAM, SSD/HDD, CPU); overrides the values below
    int  StripNoBuffering = 1;
    int  LearnTrails = 1;
    int  StartupWarmMB = 6144;      // learned hot set warmed at startup
    int  LookaheadMB = 384;         // predictive warm per newly touched area
    int  ReadAheadBlocks = 1;       // simple spatial read-ahead
    int  FullWarm = 1;              // 0 off, 1 on, 2 auto (only when RAM allows)
    int  BlockBeforeMenu = 1;       // hold the game until the preload is done
    int  BlockTimeoutSec = 5;
    int  PreloadThreads = 8;
    int  KeepFreeRAMMB = 14336;     // never warm past this much available RAM
    int  MaxWarmMBps = 900;         // throttle for background warming
    int  MaxTrails = 8;
    // cvars
    int  WriteCVars = 1;
    int  TextureStreaming = 1;
    int  Traversal = 1;
    int  ExperimentalGC = 0;
    int  StreamingPoolMB = -1;      // -1 auto from VRAM, 0 leave game default
    int  NanitePoolMB = -1;         // -1 auto, 0 leave
    int  MaxAnisotropy = 16;        // 0 leave game default
    int  PoolRTUAVTextures = 1;     // D3D12 RHI pool allocator for RT/UAV textures (off by default in UE)
    int  TransientCache = 1;        // keep transient RHI resources cached longer
    int  PooledRenderTargets = 1;   // RDG uses the persistent render target pool instead of per-frame placed resources
    int  NoMotionBlur = 1;
    int  NoChromaticAberration = 1;
    int  NoFilmGrain = 1;
    // crash fix
    int  FixNullBlueprintCalls = 1;
    // frametime
    int  NoPowerThrottling = 1;
    int  TimerResolution = 1;
    int  AboveNormalPriority = 1;
    // 1.8: ideas taken from the other game fixes on this PC (Hellraiser/RoboCop/Stellar Blade/SH2)
    int  ThreadPriority = 1;        // GameThread/RenderThread/RHIThread above normal
    int  FreeAsync = 1;             // big VirtualFree(MEM_RELEASE) done on a background thread
    int  FreeAsyncMinMB = 2;
    int  FreeAsyncMaxPendingMB = 1024;
    int  MinWorkingSetMB = 4096;    // soft minimum RAM kept for the game (0 off)
    int  CrashGuard = 1;            // 2 early exits in a row -> next start without the extras
    int  LoadingIO = 1;             // more IoStore decompression workers / buffer
    int  NoPSOEviction = 1;         // UE PSO cache: no mass eviction every 60 s
    int  NoGPUCrashDebugging = 1;   // Aftermath/breadcrumbs off (CPU on RenderThread/RHIThread)
    int  NoResidencyManagement = 1; // D3D12 MakeResident/Evict calls off (VRAM >= 12 GB)
    int  LODBoost = -1;             // 1.1.5: -1 = auto (by VRAM)              // 1.0.4: higher LOD for longer, longer draw/grass distances (less pop-in, a bit more GPU)
    int  AdaptiveRender = 1;        // 1.0.3: full game values for shadows/Lumen/Nanite while frames are calm, limited only around hitches/loading
    int  AdaptiveShadows = -1;      // 1.1.5: -1 = auto (by VRAM + CPU threads)       // 1.1.4: 0 = shadow cache updates and Nanite page installs never limited (game values always)
    int  RenderSpikes = 1;          // time-sliced sky capture, Lumen card captures, VSM pool, shadow cache, Nanite installs
    int  StreamingThreads = 1;      // texture streaming in parallel / background
    int  HLODWarmup = 1;
    int  NoIdleInBackground = 1;
    int  DirectApply = 1;
    // 1.10 adaptive streaming budget (Hogwarts/RoboCop/Hellraiser fix idea)
    int  AdaptiveStreaming = 1;
    int  AdaptiveSharePct = 40;     // share of the real frame time given to level loading
    int  AdaptiveMinMs10 = 15;      // 1.5 ms
    int  AdaptiveMaxMs10 = 60;      // 6.0 ms
    int  AdaptiveLoadingMs = 25;    // when the game is stalled loading (frames > 250 ms)
    int  HitchMs = 25;
    int  KeepRDGBuffersFrames = 900;  // 1.16: RDG buffer pool frees a buffer after 30 unused frames (0.25 s); keep it longer (0 = game)
    int  GcAfterBusy = 1;           // 1.15: hold the timed GC pass for up to 0.5 s after a hitch (OblivionPerfFix idea)
    int  EndPlaySlice = 4;          // 1.15: s.LevelStreamingRouteActorEndPlayForRemoveFromWorldGranularity (UE 5.6+, off by default)
    int  NaniteRootPages = 0;     // 1.15: r.Nanite.Streaming.NumInitialRootPages (game 2048; avoids a pool growth freeze)
    int  UltraPlusBridge = 1;
    int  DirectRuntime = 1;         // 1.0.2: without Ultra+, apply the runtime cvars ourselves (direct writes, build 27271468)
    int  EngineIniVisual = 1;       // 1.0.1: Engine.ini block with only the visual + AF cvars (reach the engine without Ultra+)
    int  EngineIniStartup = 0;      // 1.14: Engine.ini startup block without the RHI/D3D12 cvars (1.12 crashed with them)
    int  Profiler = 0;              // 1.13: on each big hitch, log where GameThread/RenderThread spent the time
    int  ProfilerMinMs = 40;
    int  ProfilerMaxReports = 60;
};
static Config g_cfg;
static bool g_prevEarlyExit;

static const char* kDefaultIni =
"; VMTraversalFix - configuracao. Apague este arquivo para restaurar os padroes.\r\n"
"; Compativel com SCSKiller: nada aqui mexe em D3D12/DXGI/PSO.\r\n"
"\r\n"
"[Prewarm]\r\n"
"; Pre-aquece os .ucas no cache do Windows (1 liga, 0 desliga)\r\n"
"Prewarm=1\r\n"
"; 1 = automatico: decide sozinho, pela RAM, pelo tipo de disco (SSD/HD) e pela CPU deste PC, quanto pre-carregar,\r\n"
";     quantas threads usar e se segura o jogo antes do menu (ignora os valores abaixo). 0 = usa os valores abaixo.\r\n"
"Auto=1\r\n"
"; Tira FILE_FLAG_NO_BUFFERING das leituras dos paks, senao o cache aquecido e ignorado\r\n"
"StripNoBuffering=1\r\n"
"; Aprende as trilhas (o que o jogo le enquanto voce anda) e salva em VMTraversalFix.trails\r\n"
"LearnTrails=1\r\n"
"; MB do conjunto aprendido aquecidos na abertura do jogo\r\n"
"StartupWarmMB=6144\r\n"
"; MB aquecidos a frente quando o jogo entra numa area nova (previsao pela trilha)\r\n"
"LookaheadMB=384\r\n"
"; Blocos de 2 MB lidos a frente do bloco que o jogo pediu\r\n"
"ReadAheadBlocks=1\r\n"
"; Carregar TODOS os paks na RAM na abertura: 0 nao, 1 sim, 2 auto (so se sobrar RAM)\r\n"
"FullWarm=1\r\n"
"; Segura o jogo (antes da janela/menu) ate o pre-carregamento terminar\r\n"
"BlockBeforeMenu=1\r\n"
"; Tempo maximo segurando o jogo (s); depois disso o resto continua em segundo plano\r\n"
"BlockTimeoutSec=5\r\n"
"; Threads de leitura do pre-carregamento\r\n"
"PreloadThreads=8\r\n"

"MaxTrails=8\r\n"
"\r\n"
"[CVars]\r\n"
"; Escreve um bloco gerenciado em %LOCALAPPDATA%\\ValorMortis\\Saved\\Config\\Windows\\Engine.ini\r\n"
"; 0 remove o bloco na proxima abertura\r\n"
"WriteCVars=1\r\n"
"; VRAM da placa em MB. 0 = detectar (no Linux/Proton a deteccao pode falhar: coloque o valor, ex. 16384)\r\n"
"VRAMMB=0\r\n"
"; escreve no Engine.ini so os ajustes visuais (motion blur, aberracao, granulado, anisotropico) - funcionam sem o Ultra+\r\n"
"EngineIniVisual=1\r\n"
"; sem o Ultra+: o proprio mod aplica os ajustes de streaming/visuais durante o jogo (com o Ultra+ ele entrega a ele)\r\n"
"DirectRuntime=1\r\n"
"Traversal=1\r\n"
"TextureStreaming=1\r\n"
"; GC incremental do UE 5.4+ (experimental; ligue so se quiser testar)\r\n"
"ExperimentalGC=0\r\n"
"; Pool de texturas em MB: -1 automatico pela VRAM, 0 deixa o padrao do jogo\r\n"
"StreamingPoolMB=-1\r\n"
"; Pool de streaming do Nanite em MB: -1 automatico, 0 padrao do jogo\r\n"
"NanitePoolMB=-1\r\n"
"; Filtro anisotropico (r.MaxAnisotropy): 16 = x16, 0 deixa o padrao do jogo\r\n"
"MaxAnisotropy=16\r\n"

"\r\n"
"[RootFix]\r\n"
"; Raiz dos engasgos: texturas UAV/render targets criadas no meio do frame.\r\n"
"; Liga o pool do proprio D3D12 RHI do UE para essas texturas (desligado de fabrica)\r\n"
"PoolRTUAVTextures=1\r\n"
"; Mantem os recursos transitorios do RHI em cache por mais tempo (menos recriacao)\r\n"
"TransientCache=1\r\n"
"; RDG usa o pool persistente de render targets em vez de recriar recursos transitorios todo frame\r\n"
"; (usa um pouco mais de VRAM; desligue se faltar VRAM)\r\n"
"PooledRenderTargets=1\r\n"
"\r\n"
"[Visual]\r\n"
"NoMotionBlur=1\r\n"
"NoChromaticAberration=1\r\n"
"NoFilmGrain=1\r\n"
"\r\n"
"[CrashFix]\r\n"
"; Evita o crash do menu principal da build 1.009 (Blueprint chama funcao nula do New Game+)\r\n"
"FixNullBlueprintCalls=1\r\n"
"\r\n"
"[Frametime]\r\n"
"NoPowerThrottling=1\r\n"
"TimerResolution=1\r\n"
"AboveNormalPriority=1\r\n"
"; GameThread, RenderThread e RHIThread em prioridade acima do normal\r\n"
"ThreadPriority=1\r\n"
"; Blocos grandes de memoria que o jogo devolve ao Windows sao liberados numa thread separada\r\n"
"; (do fix do Jedi Fallen Order, usado nos fixes do RoboCop/Hellraiser/Stellar Blade)\r\n"
"FreeAsync=1\r\n"
"FreeAsyncMinMB=2\r\n"
"FreeAsyncMaxPendingMB=1024\r\n"
"; RAM minima reservada para o jogo (MB, limitada a 25% da RAM). 0 desliga\r\n"
"MinWorkingSetMB=4096\r\n"
"\r\n"
"[Safety]\r\n"
"; Se o jogo fechar nos primeiros 90 s duas vezes seguidas, a proxima abertura entra em modo seguro\r\n"
"; (so a correcao do crash do menu fica ligada). Apague VMTraversalFix.guard para sair do modo seguro.\r\n"
"CrashGuard=1\r\n"
"\r\n"
"[Extra]\r\n"
"; Mais threads descompactando os dados do jogo (IoStore) e buffer maior\r\n"
"LoadingIO=1\r\n"
"; Cache de PSOs do Unreal: nao apagar centenas de pipelines a cada 60 s (pico periodico na RHIThread)\r\n"
"NoPSOEviction=1\r\n"
"; NVIDIA Aftermath / breadcrumbs desligados (custo de CPU na RenderThread/RHIThread; imagem igual)\r\n"
"NoGPUCrashDebugging=1\r\n"
"; Sem gerenciamento de residencia do D3D12 (chamadas MakeResident/Evict que travam a RHIThread). So com 12 GB+ de VRAM\r\n"
"NoResidencyManagement=1\r\n"
"; Picos de GPU/RenderThread espalhados: captura do ceu em partes, menos capturas Lumen por frame,\r\n"
"; pool de sombras virtuais maior, cache de sombras atualizado aos poucos, paginas Nanite aos poucos\r\n"
"RenderSpikes=1\r\n"
"; 1 = sombras, Lumen e Nanite na qualidade do jogo enquanto o frame esta folgado; o limite so entra em carregamentos e por 1 s apos um engasgo\r\n"
"AdaptiveRender=1\r\n"
"; 0 = sombras (cache de sombras) e Nanite nunca limitados, nem em carregamentos | 1 = limitados so em carregamentos\r\n"
"; auto = 0 em PCs com 12 GB+ de VRAM e 12+ threads de CPU, 1 nos outros\r\n"
"AdaptiveShadows=auto\r\n"
"\r\n[Quality]\r\n"
"; menos pop-in: modelos ficam no detalhe maximo por mais distancia, objetos e grama aparecem mais longe.\r\n"
"; 0 = jogo | 1 = alto (LOD 0,6x, distancia 1,5x) | 2 = maximo (LOD 0,4x, distancia 2x). Custa um pouco de GPU, nao de CPU.\r\n"
"; auto = 2 com 16 GB+ de VRAM, 1 com 10 GB+, 0 abaixo disso\r\n"
"LODBoost=auto\r\n"
"; Streaming de texturas em paralelo ao tick dos niveis, pool fixo\r\n"
"StreamingThreads=1\r\n"
"; Modelos de longe (HLOD) da proxima area aquecidos alguns frames antes de aparecer\r\n"
"HLODWarmup=1\r\n"
"; Jogo nao fica ocioso quando perde o foco\r\n"
"NoIdleInBackground=1\r\n"
"; Confere no jogo rodando se as cvars pegaram; as que nao pegaram e sao conhecidas nesta build sao escritas direto\r\n"
"DirectApply=1\r\n"
"\r\n"
"[Adaptive]\r\n"
"; Tempo de carregamento de areas por frame segue a folga real do frame (dilui o carregamento no jogo)\r\n"
"; e sobe muito quando o jogo esta parado carregando (acelera telas de carregamento/portas).\r\n"
"; Logo depois de um engasgo recua para o minimo por 1 s. Tambem mede o frametime e escreve no log.\r\n"
"Enable=1\r\n"
"SharePct=40\r\n"
"; minimo e maximo em decimos de ms (15 = 1,5 ms; 60 = 6 ms)\r\n"
"MinMsX10=15\r\n"
"MaxMsX10=60\r\n"
"LoadingMs=25\r\n"
"; frame acima disto (ms) conta como engasgo no log\r\n"
"HitchMs=25\r\n"
"; segura a coleta de lixo agendada ate 0,5 s depois de um engasgo (nao empilha dois picos)\r\n"
"GcAfterBusy=1\r\n"
"; buffers da GPU guardados por N frames sem uso antes de liberar (o jogo usa 30 = 0,25 s; girar a camera recria) 0 = jogo\r\n"
"KeepRDGBuffersFrames=900\r\n"
"; saida de celulas: avisa N atores por frame em vez de todos num frame (0 = jeito do jogo)\r\n"
"EndPlaySlice=4\r\n"
"; paginas raiz do Nanite reservadas no inicio (0 = jeito do jogo, 2048)\r\n"
"NaniteRootPages=0\r\n"
"\r\n[Profiler]\r\n"
"; diagnostico: em engasgos grandes, anota no log onde o jogo gastou o tempo (custa um pouco de CPU)\r\n"
"Enable=0\r\n";

static void LoadConfig() {
    std::wstring ini = PathJoin(g_dir, L"VMTraversalFix.ini");
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        HANDLE h = CreateFileW(ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD w; WriteFile(h, kDefaultIni, (DWORD)strlen(kDefaultIni), &w, nullptr);
            CloseHandle(h);
        }
    }
    auto I = [&](const wchar_t* sec, const wchar_t* key, int& v) {
        v = (int)GetPrivateProfileIntW(sec, key, v, ini.c_str());
    };
    I(L"Prewarm", L"Prewarm", g_cfg.Prewarm);
    I(L"Prewarm", L"Auto", g_cfg.PrewarmAuto);
    I(L"Prewarm", L"StripNoBuffering", g_cfg.StripNoBuffering);
    I(L"Prewarm", L"LearnTrails", g_cfg.LearnTrails);
    I(L"Prewarm", L"StartupWarmMB", g_cfg.StartupWarmMB);
    I(L"Prewarm", L"LookaheadMB", g_cfg.LookaheadMB);
    I(L"Prewarm", L"ReadAheadBlocks", g_cfg.ReadAheadBlocks);
    I(L"Prewarm", L"FullWarm", g_cfg.FullWarm);
    I(L"Prewarm", L"BlockBeforeMenu", g_cfg.BlockBeforeMenu);
    I(L"Prewarm", L"BlockTimeoutSec", g_cfg.BlockTimeoutSec);
    I(L"Prewarm", L"PreloadThreads", g_cfg.PreloadThreads);
    I(L"Prewarm", L"KeepFreeRAMMB", g_cfg.KeepFreeRAMMB);
    I(L"Prewarm", L"MaxWarmMBps", g_cfg.MaxWarmMBps);
    I(L"Prewarm", L"MaxTrails", g_cfg.MaxTrails);
    I(L"CVars", L"WriteCVars", g_cfg.WriteCVars);
    I(L"CVars", L"Traversal", g_cfg.Traversal);
    I(L"CVars", L"TextureStreaming", g_cfg.TextureStreaming);
    I(L"CVars", L"ExperimentalGC", g_cfg.ExperimentalGC);
    I(L"CVars", L"StreamingPoolMB", g_cfg.StreamingPoolMB);
    I(L"CVars", L"NanitePoolMB", g_cfg.NanitePoolMB);
    I(L"CVars", L"MaxAnisotropy", g_cfg.MaxAnisotropy);
    I(L"RootFix", L"PoolRTUAVTextures", g_cfg.PoolRTUAVTextures);
    I(L"RootFix", L"TransientCache", g_cfg.TransientCache);
    I(L"RootFix", L"PooledRenderTargets", g_cfg.PooledRenderTargets);
    I(L"Visual", L"NoMotionBlur", g_cfg.NoMotionBlur);
    I(L"Visual", L"NoChromaticAberration", g_cfg.NoChromaticAberration);
    I(L"Visual", L"NoFilmGrain", g_cfg.NoFilmGrain);
    I(L"CrashFix", L"FixNullBlueprintCalls", g_cfg.FixNullBlueprintCalls);
    I(L"Frametime", L"NoPowerThrottling", g_cfg.NoPowerThrottling);
    I(L"Frametime", L"TimerResolution", g_cfg.TimerResolution);
    I(L"Frametime", L"AboveNormalPriority", g_cfg.AboveNormalPriority);
    I(L"Frametime", L"ThreadPriority", g_cfg.ThreadPriority);
    I(L"Frametime", L"FreeAsync", g_cfg.FreeAsync);
    I(L"Frametime", L"FreeAsyncMinMB", g_cfg.FreeAsyncMinMB);
    I(L"Frametime", L"FreeAsyncMaxPendingMB", g_cfg.FreeAsyncMaxPendingMB);
    I(L"Frametime", L"MinWorkingSetMB", g_cfg.MinWorkingSetMB);
    I(L"Safety", L"CrashGuard", g_cfg.CrashGuard);
    I(L"Extra", L"LoadingIO", g_cfg.LoadingIO);
    I(L"Extra", L"NoPSOEviction", g_cfg.NoPSOEviction);
    I(L"Extra", L"NoGPUCrashDebugging", g_cfg.NoGPUCrashDebugging);
    I(L"Extra", L"NoResidencyManagement", g_cfg.NoResidencyManagement);
    I(L"Extra", L"RenderSpikes", g_cfg.RenderSpikes);
    I(L"Extra", L"StreamingThreads", g_cfg.StreamingThreads);
    I(L"Extra", L"HLODWarmup", g_cfg.HLODWarmup);
    I(L"Extra", L"NoIdleInBackground", g_cfg.NoIdleInBackground);
    I(L"Extra", L"DirectApply", g_cfg.DirectApply);
    I(L"Adaptive", L"Enable", g_cfg.AdaptiveStreaming);
    I(L"Adaptive", L"SharePct", g_cfg.AdaptiveSharePct);
    I(L"Adaptive", L"MinMsX10", g_cfg.AdaptiveMinMs10);
    I(L"Adaptive", L"MaxMsX10", g_cfg.AdaptiveMaxMs10);
    I(L"Adaptive", L"LoadingMs", g_cfg.AdaptiveLoadingMs);
    I(L"Adaptive", L"HitchMs", g_cfg.HitchMs);
    I(L"Adaptive", L"GcAfterBusy", g_cfg.GcAfterBusy);
    I(L"Adaptive", L"KeepRDGBuffersFrames", g_cfg.KeepRDGBuffersFrames);
    I(L"Adaptive", L"EndPlaySlice", g_cfg.EndPlaySlice);
    I(L"Adaptive", L"NaniteRootPages", g_cfg.NaniteRootPages);
    I(L"CVars", L"UltraPlusBridge", g_cfg.UltraPlusBridge);
    I(L"CVars", L"EngineIniStartup", g_cfg.EngineIniStartup);
    I(L"CVars", L"EngineIniVisual", g_cfg.EngineIniVisual);
    I(L"CVars", L"DirectRuntime", g_cfg.DirectRuntime);
    I(L"Extra", L"AdaptiveRender", g_cfg.AdaptiveRender);
    auto A = [&](const wchar_t* sec, const wchar_t* key, int& v) {   // number or "auto" (-1)
        wchar_t b[32] = {};
        GetPrivateProfileStringW(sec, key, L"", b, 32, ini.c_str());
        if (!b[0] || !_wcsicmp(b, L"auto")) return;   // keep the default (auto)
        v = _wtoi(b);
    };
    A(L"Extra", L"AdaptiveShadows", g_cfg.AdaptiveShadows);
    A(L"Quality", L"LODBoost", g_cfg.LODBoost);
    I(L"Profiler", L"Enable", g_cfg.Profiler);
    I(L"CVars", L"VRAMMB", g_vramOverrideMB);
    I(L"Profiler", L"MinMs", g_cfg.ProfilerMinMs);
    I(L"Profiler", L"MaxReports", g_cfg.ProfilerMaxReports);
    if (g_cfg.FreeAsyncMinMB < 1) g_cfg.FreeAsyncMinMB = 1;
    if (g_cfg.MaxTrails < 1) g_cfg.MaxTrails = 1;
    if (g_cfg.MaxTrails > 32) g_cfg.MaxTrails = 32;
    if (g_cfg.ReadAheadBlocks < 0) g_cfg.ReadAheadBlocks = 0;
    if (g_cfg.ReadAheadBlocks > 16) g_cfg.ReadAheadBlocks = 16;
}

// ---------------------------------------------------------------------------------------
// Frametime tweaks (process level, no hooks)
// ---------------------------------------------------------------------------------------

static void ApplyFrametime() {
    if (g_cfg.NoPowerThrottling) {
        PROCESS_POWER_THROTTLING_STATE st{};
        st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | 0x4 /*IGNORE_TIMER_RESOLUTION*/;
        st.StateMask = 0; // 0 = throttling off for the masked features
        BOOL ok = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof(st));
        Log(L"frametime: power throttling (EcoQoS) off: %ls", ok ? L"ok" : L"failed");
    }
    if (g_cfg.TimerResolution) {
        typedef LONG(NTAPI * NtSetTimerResolution_t)(ULONG, BOOLEAN, PULONG);
        auto f = (NtSetTimerResolution_t)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetTimerResolution");
        ULONG cur = 0;
        if (f) {
            LONG s = f(5000, TRUE, &cur);
            Log(L"frametime: timer resolution request 0.5 ms -> now %.3f ms (status 0x%08X)", cur / 10000.0, (unsigned)s);
        }
    }
    if (g_cfg.AboveNormalPriority) {
        BOOL ok = SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
        Log(L"frametime: process priority Above Normal: %ls", ok ? L"ok" : L"failed");
    }
}

// ---------------------------------------------------------------------------------------
// CVars via the user Engine.ini (read by the engine after this DLL loads)
// ---------------------------------------------------------------------------------------


static uint64_t QueryVRAMMB();
// 1.1.5: settings left on "auto" are chosen from the PC, so every player gets the tuned values
static void ResolveAuto() {
    uint64_t vram = QueryVRAMMB();
    DWORD cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    bool autoLod = g_cfg.LODBoost < 0, autoSh = g_cfg.AdaptiveShadows < 0;
    if (autoLod) g_cfg.LODBoost = vram >= 16000 ? 2 : (vram >= 10000 || vram == 0) ? 1 : 0;
    if (autoSh) g_cfg.AdaptiveShadows = (vram >= 12000 && cpus >= 12) ? 0 : 1;
    Log(L"auto: VRAM %llu MB, %lu CPU threads -> LODBoost %d%ls, AdaptiveShadows %d%ls, virtual shadow pages %ls",
        (unsigned long long)vram, cpus, g_cfg.LODBoost, autoLod ? L" (auto)" : L" (ini)",
        g_cfg.AdaptiveShadows, autoSh ? L" (auto)" : L" (ini)",
        vram >= 10000 ? L"8192" : vram >= 6000 ? L"4096" : L"game");
}
static bool IsWine() { HMODULE n = GetModuleHandleW(L"ntdll.dll"); return n && GetProcAddress(n, "wine_get_version"); }
static uint64_t QueryVRAMMBReg();
static uint64_t QueryVRAMMB() {
    // 1.0: [CVars] VRAMMB overrides (Linux/Proton has no display-class registry with the VRAM size)
    if (g_vramOverrideMB > 0) return (uint64_t)g_vramOverrideMB;
    return QueryVRAMMBReg();
}
static uint64_t QueryVRAMMBReg() {
    // Read the dedicated memory of NVIDIA/AMD/Intel display adapters from the registry
    // (no DXGI call, so nothing of SCSKiller's DXGI hooks is involved).
    const wchar_t* cls = L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
    HKEY hc;
    uint64_t best = 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, cls, 0, KEY_READ, &hc) != ERROR_SUCCESS) return 0;
    for (DWORD i = 0;; i++) {
        wchar_t name[64]; DWORD nl = 64;
        if (RegEnumKeyExW(hc, i, name, &nl, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        HKEY hk;
        if (RegOpenKeyExW(hc, name, 0, KEY_READ, &hk) != ERROR_SUCCESS) continue;
        uint64_t q = 0; DWORD sz = sizeof(q), type = 0;
        if (RegQueryValueExW(hk, L"HardwareInformation.qwMemorySize", nullptr, &type, (BYTE*)&q, &sz) == ERROR_SUCCESS && type == REG_QWORD) {
            best = std::max(best, q);
        } else {
            DWORD d = 0; sz = sizeof(d);
            if (RegQueryValueExW(hk, L"HardwareInformation.MemorySize", nullptr, &type, (BYTE*)&d, &sz) == ERROR_SUCCESS)
                best = std::max<uint64_t>(best, d);
        }
        RegCloseKey(hk);
    }
    RegCloseKey(hc);
    return best / (1024 * 1024);
}

static std::string BuildCVarBlock(uint64_t vramMB) {
    std::string b;
    char line[160];
    auto add = [&](const char* k, const char* v) { snprintf(line, sizeof line, "%s=%s\r\n", k, v); b += line; };
    auto addi = [&](const char* k, long long v) { snprintf(line, sizeof line, "%s=%lld\r\n", k, v); b += line; };

    if (g_cfg.Traversal) {
        // Spread level-streaming work over more frames instead of one long hitch.
        add("s.AsyncLoadingTimeLimit", "3");
        add("s.PriorityAsyncLoadingExtraTime", "10");
        add("s.LevelStreamingActorsUpdateTimeLimit", "1");   // the game itself uses 1.0; more = longer actor-registration spikes
        add("s.PriorityLevelStreamingActorsUpdateExtraTime", "2");
        add("s.LevelStreamingComponentsRegistrationGranularity", "1");   // 1.15: check the time limit after every component (game 10)
        if (g_cfg.EndPlaySlice > 0) addi("s.LevelStreamingRouteActorEndPlayForRemoveFromWorldGranularity", g_cfg.EndPlaySlice);
        add("s.LevelStreamingComponentsUnregistrationGranularity", "2");
        add("s.UnregisterComponentsTimeLimit", "1");
        // A full GC right after each streamed-out level is the classic traversal hitch.
        add("s.ForceGCAfterLevelStreamedOut", "0");
        add("gc.IncrementalBeginDestroyEnabled", "1");
        add("gc.TimeBetweenPurgingPendingKillObjects", "90");
        // 1.8 (from the RoboCop/Hellraiser/Stellar Blade fixes)
        add("s.AsyncLoadingUseFullTimeLimit", "0");
        add("s.LevelStreamingAddPrimitiveGranularity", "25");
        add("s.UseBackgroundLevelStreaming", "1");
        add("s.ContinuouslyIncrementalGCWhileLevelsPendingPurge", "1");
        add("gc.IncrementalGCTimePerFrame", "0.002");
        add("gc.AllowParallelGC", "1");
        add("gc.FlushStreamingOnGC", "0");
    }
    if (g_cfg.LoadingIO) {
        SYSTEM_INFO si; GetSystemInfo(&si);
        int w = (int)si.dwNumberOfProcessors / 2; w = w < 4 ? 4 : w > 6 ? 6 : w;
        addi("s.IoDispatcherDecompressionWorkerCount", w);
        add("s.IoDispatcherBufferMemoryMB", "64");
    }
    if (g_cfg.NoPSOEviction) {
        MEMORYSTATUSEX ms{ sizeof ms }; GlobalMemoryStatusEx(&ms);
        add("r.pso.evictiontime", ms.ullTotalPhys >= (15ull << 30) ? "0" : "300");
        add("r.pso.EnableAsyncCacheConsolidation", "1");
    }
    if (g_cfg.NoGPUCrashDebugging) {
        add("r.GPUCrashDebugging", "0");
        add("r.GPUCrashDebugging.Aftermath", "0");
        add("r.GPUCrashDebugging.Aftermath.Markers", "0");
        add("r.GPUCrashDebugging.Aftermath.ShaderRegistration", "0");
        add("r.GPUCrashDebugging.Aftermath.ResourceTracking", "0");
        add("r.GPUCrashDebugging.Aftermath.Callstack", "0");
        add("r.GPUCrashDebugging.Aftermath.TrackAll", "0");
        add("r.GPUCrashDebugging.Breadcrumbs", "0");
    }
    if (g_cfg.NoResidencyManagement && vramMB >= 12000) add("D3D12.ResidencyManagement", "0");
    if (g_cfg.RenderSpikes) {
        add("r.SkyLight.RealTimeReflectionCapture.TimeSlice", "1");
        add("r.SkyLight.RealTimeReflectionCapture.TimeSlice.SkyCloudCubeFacePerFrame", "1");
        add("r.SceneCapture.CubeSinglePass", "1");
        add("r.SceneRenderTargetResizeMethod", "2");
        add("r.LumenScene.SurfaceCache.CardCapturesPerFrame", "150");
        if (vramMB >= 10000) add("r.Shadow.Virtual.MaxPhysicalPages", "8192");
        else if (vramMB >= 6000) add("r.Shadow.Virtual.MaxPhysicalPages", "4096");   // 1.1.5: game uses 2048
        add("r.Shadow.MaxNumPointShadowCacheUpdatesPerFrame", "2");
        add("r.Shadow.MaxNumSpotShadowCacheUpdatesPerFrame", "2");
        add("r.Nanite.Streaming.MaxPageInstallsPerFrame", "64");
        if (g_cfg.NaniteRootPages > 2048 && vramMB >= 15000) addi("r.Nanite.Streaming.NumInitialRootPages", std::min(g_cfg.NaniteRootPages, 8192));
    }
    if (g_cfg.StreamingThreads) {
        add("r.Streaming.OverlapAssetAndLevelTicks", "1");
        add("r.Streaming.UseBackgroundThreadPool", "1");
        add("r.Streaming.AllowParallelStreamingRenderAssets", "1");
        if (vramMB >= 15000) add("r.Streaming.UseFixedPoolSize", "1");
    }
    if (g_cfg.HLODWarmup) {
        add("wp.Runtime.HLOD.WarmupEnabled", "1");
        add("wp.Runtime.HLOD.WarmupNanite", "1");
        add("wp.Runtime.HLOD.WarmupVT", "1");
        add("wp.Runtime.HLOD.WarmupNumFrames", "5");
    }
    if (g_cfg.NoIdleInBackground) add("t.IdleWhenNotForeground", "0");
    if (g_cfg.MaxAnisotropy > 0) addi("r.MaxAnisotropy", std::min(g_cfg.MaxAnisotropy, 16));
    if (g_cfg.LODBoost >= 1) {
        bool mx = g_cfg.LODBoost >= 2;
        add("r.StaticMeshLODDistanceScale", mx ? "0.4" : "0.6");   // < 1: higher LODs kept further away
        add("r.ViewDistanceScale", mx ? "2" : "1.5");             // draw distance of objects
        add("grass.CullDistanceScale", mx ? "2" : "1.5");
        add("foliage.DitheredLOD", "1");                          // LOD changes fade instead of popping
    }
    if (g_cfg.PoolRTUAVTextures) {
        // bytes: 256 MB pools, allocations up to 64 MB placed in them instead of committed
        add("d3d12.PoolAllocator.RTUAVTextureVRAMPoolSize", "268435456");
        add("d3d12.PoolAllocator.RTUAVTextureMaxAllocationSize", "67108864");
        add("d3d12.PoolAllocator.ReadOnlyTextureVRAMPoolSize", "268435456");
    }
    if (g_cfg.TransientCache) {
        add("RHI.TransientAllocator.TextureCacheSize", "256");
        add("RHI.TransientAllocator.BufferCacheSize", "256");
        add("RHI.TransientAllocator.GarbageCollectLatency", "64");
    }
    if (g_cfg.PooledRenderTargets && vramMB >= 16000) {
        add("r.RDG.TransientAllocator", "0");
        add("r.RDG.TransientExtractedResources", "0");
    }
    if (g_cfg.NoMotionBlur) { add("r.MotionBlurQuality", "0"); add("r.DefaultFeature.MotionBlur", "0"); add("r.MotionBlur.Max", "0"); }
    if (g_cfg.NoChromaticAberration) { add("r.SceneColorFringeQuality", "0"); add("r.SceneColorFringe.Max", "0"); }
    if (g_cfg.NoFilmGrain) add("r.FilmGrain", "0");
    if (g_cfg.ExperimentalGC) {
        add("gc.AllowIncrementalReachability", "1");
        add("gc.IncrementalReachabilityTimeLimit", "0.002");
        add("gc.AllowIncrementalGather", "1");
    }
    if (g_cfg.TextureStreaming) {
        long long pool = g_cfg.StreamingPoolMB;
        if (pool < 0) {
            pool = vramMB >= 28000 ? 10240 : vramMB >= 20000 ? 6144 : vramMB >= 15000 ? 4096 : vramMB >= 11000 ? 3072 : 0;
        }
        if (pool > 0) {
            addi("r.Streaming.PoolSize", pool);
            add("r.Streaming.LimitPoolSizeToVRAM", "1");
        }
        // More mip uploads in flight, and textures behind the camera are kept, so turning
        // around / entering an area doesn't show low mips or re-stream them.
        add("r.Streaming.MaxTempMemoryAllowed", "128");
        add("r.Streaming.FramesForFullUpdate", "3");
        add("r.Streaming.HiddenPrimitiveScale", "1");
        add("r.Streaming.AmortizeCPUToGPUCopy", "1");
        add("r.Streaming.MaxNumTexturesToStreamPerFrame", "32");
        add("r.Streaming.DropMips", "0");
        // don't shrink the texture pool (and re-stream mips) when the RHI thinks it is over budget
        if (vramMB >= 20000) add("D3D12.AdjustTexturePoolSizeBasedOnBudget", "0");
        add("r.VT.MaxUploadsPerFrame", "16");
        long long npool = g_cfg.NanitePoolMB;
        if (npool < 0) npool = vramMB >= 28000 ? 2048 : vramMB >= 15000 ? 1024 : 0;
        // Keep render targets pooled instead of freeing and re-creating them (fewer
        // UAV/RT creations = fewer D3D12 create hitches; complements SCSKiller's heap pool).
        if (vramMB >= 28000) add("r.RenderTargetPoolMin", "8192");   // 1.17: 4096 still re-created 17 textures every ~8 s
        else if (vramMB >= 20000) add("r.RenderTargetPoolMin", "2048");
        else if (vramMB >= 12000) add("r.RenderTargetPoolMin", "1024");
        if (npool > 0) {
            addi("r.Nanite.Streaming.StreamingPoolSize", npool);
            add("r.Nanite.Streaming.MaxPendingPages", "256");
        }
    }
    return b;
}

static std::string g_cvarBody;
static std::wstring g_cmdAppendW;
static std::string g_cmdAppendA;
typedef LPWSTR(WINAPI* GetCommandLineW_t)();
typedef LPSTR(WINAPI* GetCommandLineA_t)();
static GetCommandLineW_t oGetCommandLineW;
static GetCommandLineA_t oGetCommandLineA;
static std::wstring g_cmdW;
static std::string g_cmdA;
static INIT_ONCE g_cmdOnceW = INIT_ONCE_STATIC_INIT, g_cmdOnceA = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK BuildCmdW(PINIT_ONCE, PVOID, PVOID*) { g_cmdW = std::wstring(oGetCommandLineW()) + g_cmdAppendW; return TRUE; }
static BOOL CALLBACK BuildCmdA(PINIT_ONCE, PVOID, PVOID*) { g_cmdA = std::string(oGetCommandLineA()) + g_cmdAppendA; return TRUE; }
static void WaitForPreload();
static LPWSTR WINAPI hkGetCommandLineW() { static LONG once; if (InterlockedExchange(&once, 1) == 0) WaitForPreload(); InitOnceExecuteOnce(&g_cmdOnceW, BuildCmdW, nullptr, nullptr); return (LPWSTR)g_cmdW.c_str(); }
static LPSTR WINAPI hkGetCommandLineA() { InitOnceExecuteOnce(&g_cmdOnceA, BuildCmdA, nullptr, nullptr); return (LPSTR)g_cmdA.c_str(); }
static int PatchIAT(HMODULE mod, const char* func, void* hook, void** orig);

static const char* kBegin = "; >>> VMTraversalFix (managed block, edit VMTraversalFix.ini instead)";
static const char* kEnd = "; <<< VMTraversalFix";


static bool WriteWholeFile(const std::wstring& path, const std::string& text) {
    std::wstring tmp = path + L".vmtf.tmp";
    HANDLE w = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (w == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0; BOOL ok = WriteFile(w, text.data(), (DWORD)text.size(), &wr, nullptr); CloseHandle(w);
    if (!ok || wr != text.size()) { DeleteFileW(tmp.c_str()); return false; }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}
static std::string ReadWholeFile(const std::wstring& path, bool* exists = nullptr) {
    std::string text;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (exists) *exists = h != INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) return text;
    LARGE_INTEGER sz; GetFileSizeEx(h, &sz);
    if (sz.QuadPart < (1 << 24)) {
        text.resize((size_t)sz.QuadPart);
        DWORD r = 0; ReadFile(h, text.data(), (DWORD)text.size(), &r, nullptr);
        text.resize(r);
    }
    CloseHandle(h);
    return text;
}
static void StripBlock(std::string& text, const char* begin, const char* end) {
    size_t a = text.find(begin);
    if (a == std::string::npos) return;
    size_t e = text.find(end, a);
    if (e == std::string::npos) return;
    e += strlen(end);
    while (e < text.size() && (text[e] == '\r' || text[e] == '\n')) e++;
    while (a > 0 && (text[a - 1] == '\r' || text[a - 1] == '\n')) a--;
    text.erase(a, e - a);
}

// Runtime cvars handed to Ultra+ (it applies every section of RuntimeSettings.ini through the
// engine console once the game runs, which the command line couldn't do). Left out: startup-only
// settings, ones our adaptive budget owns, ones Ultra+ manages itself, and the motion blur
// cvars (Ultra+ keeps r.MotionBlur.Amount off 0 as a DLSS safeguard).
static bool ForUltraPlus(const std::string& k) {
    static const char* skipPrefix[] = { "s.IoDispatcher", "d3d12.", "D3D12.", "RHI.", "r.GPUCrashDebugging", "r.RDG.",
        "r.MotionBlur", "r.DefaultFeature.MotionBlur", "r.LumenScene.SurfaceCache.CardCapturesPerFrame",
        "r.Nanite.Streaming", "s.AsyncLoadingTimeLimit", "s.LevelStreamingActorsUpdateTimeLimit",
        "r.Shadow.MaxNumPointShadowCacheUpdatesPerFrame", "r.Shadow.MaxNumSpotShadowCacheUpdatesPerFrame", "r.pso.", "r.Streaming.PoolSize", "r.Streaming.UseFixedPoolSize",
        "r.Streaming.LimitPoolSizeToVRAM", "r.RenderTargetPoolMin", "s.AsyncLoadingThreadEnabled" };
    for (auto pfx : skipPrefix) if (!k.compare(0, strlen(pfx), pfx)) return false;
    return true;
}
static const char* kUpBegin = "; >>> VMTraversalFix (managed by VMTraversalFix.asi, rewritten at every launch)";
static const char* kUpEnd = "; <<< VMTraversalFix";

static void WriteUltraPlusSection(const std::string& body) {
    std::wstring path = PathJoin(g_dir, L"ue4ss\\Mods\\UltraPlusExtensions\\scripts\\config\\RuntimeSettings.ini");
    bool exists = false;
    std::string text = ReadWholeFile(path, &exists);
    if (!exists) return;
    StripBlock(text, kUpBegin, kUpEnd);
    int n = 0;
    std::string sec;
    if (g_cfg.WriteCVars && g_cfg.UltraPlusBridge) {
        size_t pos = 0;
        while (pos < body.size()) {
            size_t e = body.find("\r\n", pos);
            if (e == std::string::npos) e = body.size();
            std::string line = body.substr(pos, e - pos);
            pos = e + 2;
            size_t eq = line.find('=');
            if (eq == std::string::npos || !ForUltraPlus(line.substr(0, eq))) continue;
            sec += line; sec += "\r\n"; n++;
        }
    }
    if (n) {
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) text.pop_back();
        text += "\r\n\r\n"; text += kUpBegin; text += "\r\n[VMTraversalFix]\r\n"; text += sec; text += kUpEnd; text += "\r\n";
    } else {
        text += "\r\n";
    }
    bool ok = WriteWholeFile(path, text);
    Log(L"ultra+: %d runtime cvars handed to Ultra+ in RuntimeSettings.ini [VMTraversalFix]: %ls", n, ok ? L"ok" : L"write failed");
}

static void ApplyCVars() {
    // kernel32 only: this runs inside DllMain (loader lock), so no shell32/COM here.
    wchar_t la[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH);
    if (!n || n >= MAX_PATH) { Log(L"cvars: LOCALAPPDATA not set"); return; }
    std::wstring dir = la;
    for (const wchar_t* part : { L"\\ValorMortis", L"\\Saved", L"\\Config", L"\\Windows" }) {
        dir += part;
        CreateDirectoryW(dir.c_str(), nullptr);
    }
    std::wstring path = dir + L"\\Engine.ini";

    std::string text;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz; GetFileSizeEx(h, &sz);
        if (sz.QuadPart < (1 << 24)) {
            text.resize((size_t)sz.QuadPart);
            DWORD r = 0; ReadFile(h, text.data(), (DWORD)text.size(), &r, nullptr);
            text.resize(r);
        }
        CloseHandle(h);
    }
    // remove the old managed block
    size_t a = text.find(kBegin);
    if (a != std::string::npos) {
        size_t e = text.find(kEnd, a);
        if (e != std::string::npos) {
            e += strlen(kEnd);
            while (e < text.size() && (text[e] == '\r' || text[e] == '\n')) e++;
            text.erase(a, e - a);
        }
    }
    uint64_t vram = QueryVRAMMB();
    // 1.12: the command line override doesn't reach the engine (readback in 1.11), so the startup
    // block goes into the user Engine.ini again, rewritten at every launch before the engine reads it
    // (the game deletes the file on exit, which doesn't matter).
    std::wstring marker = PathJoin(g_dir, L"VMTraversalFix.engineini");
    std::wstring disabled = PathJoin(g_dir, L"VMTraversalFix.engineini.disabled");
    if (GetFileAttributesW(marker.c_str()) != INVALID_FILE_ATTRIBUTES && g_prevEarlyExit) {
        // the last run wrote the Engine.ini block and didn't reach 90 s: don't risk it again
        HANDLE d = CreateFileW(disabled.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (d != INVALID_HANDLE_VALUE) CloseHandle(d);
        Log(L"cvars: the last run with the Engine.ini block closed early; the block is now off (delete VMTraversalFix.engineini.disabled to retry)");
    }
    {
        std::wstring dm = PathJoin(g_dir, L"VMTraversalFix.direct");
        if (GetFileAttributesW(dm.c_str()) != INVALID_FILE_ATTRIBUTES && g_prevEarlyExit) {
            HANDLE d = CreateFileW(PathJoin(g_dir, L"VMTraversalFix.direct.disabled").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (d != INVALID_HANDLE_VALUE) CloseHandle(d);
            Log(L"direct: the last run closed early after the runtime cvars were written; they are now off (delete VMTraversalFix.direct.disabled to retry)");
        }
        DeleteFileW(dm.c_str());
    }
    DeleteFileW(marker.c_str());
    bool notDisabled = GetFileAttributesW(disabled.c_str()) == INVALID_FILE_ATTRIBUTES;
    bool engineIniOn = (g_cfg.EngineIniStartup || g_cfg.EngineIniVisual) && notDisabled;
    if (g_cfg.WriteCVars && engineIniOn) {
        std::string all = BuildCVarBlock(vram), blk;
        int skipped = 0;
        for (size_t pos = 0; pos < all.size();) {
            size_t e = all.find("\r\n", pos); if (e == std::string::npos) e = all.size();
            std::string line = all.substr(pos, e - pos); pos = e + 2;
            if (line.empty()) continue;
            static const char* risky[] = { "d3d12.", "D3D12.", "RHI.", "r.GPUCrashDebugging", "r.RDG." };
            bool bad = false;
            for (auto r : risky) if (!line.compare(0, strlen(r), r)) bad = true;
            if (!g_cfg.EngineIniStartup) {
                // visual-only block: motion blur, chromatic aberration, film grain, anisotropic filtering
                static const char* vis[] = { "r.MotionBlur", "r.DefaultFeature.MotionBlur", "r.SceneColorFringe", "r.FilmGrain", "r.MaxAnisotropy" };
                bool v = false;
                for (auto q : vis) if (!line.compare(0, strlen(q), q)) v = true;
                if (!v) bad = true;
            }
            if (bad) { skipped++; continue; }
            blk += line; blk += "\r\n";
        }
        HANDLE mk = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (mk != INVALID_HANDLE_VALUE) CloseHandle(mk);
        if (g_cfg.EngineIniStartup) Log(L"cvars: Engine.ini block without %d RHI/D3D12 settings (those crashed in 1.12)", skipped);
        else Log(L"cvars: Engine.ini visual block (motion blur, chromatic aberration, film grain, anisotropic)");
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n')) text.pop_back();
        if (!text.empty()) text += "\r\n\r\n";
        text += kBegin; text += "\r\n[SystemSettings]\r\n"; text += blk; text += kEnd; text += "\r\n";
        bool ok = WriteWholeFile(path, text);
        Log(L"cvars: managed [SystemSettings] block written to %ls: %ls", path.c_str(), ok ? L"ok" : L"failed");
    } else if (a != std::string::npos) {
        std::wstring tmp = path + L".vmtf.tmp";
        HANDLE w = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (w != INVALID_HANDLE_VALUE) {
            DWORD wr; WriteFile(w, text.data(), (DWORD)text.size(), &wr, nullptr); CloseHandle(w);
            MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
            Log(L"cvars: removed the old managed block from %ls", path.c_str());
        }
    }
    if (!g_cfg.WriteCVars) { WriteUltraPlusSection(""); Log(L"cvars: off"); return; }
    // "-ini:Engine:[SystemSettings]:k=v,[SystemSettings]:k2=v2" is applied by the engine when it
    // builds its config, before the SystemSettings cvars are read, and is never saved back.
    std::string body = BuildCVarBlock(vram);
    g_cvarBody = body;
    WriteUltraPlusSection(body);
    std::wstring arg = L" -ini:Engine:";
    size_t pos = 0; int count = 0;
    while (pos < body.size()) {
        size_t e = body.find("\r\n", pos);
        if (e == std::string::npos) e = body.size();
        std::string line = body.substr(pos, e - pos);
        pos = e + 2;
        if (line.empty()) continue;
        if (count++) arg += L",";
        arg += L"[SystemSettings]:";
        arg += std::wstring(line.begin(), line.end());
    }
    g_cmdAppendW = arg;
    g_cmdAppendA = std::string(arg.begin(), arg.end());
    Log(L"cvars: %d cvars for the command line (VRAM %llu MB):%ls", count, (unsigned long long)vram, arg.c_str());
}

// ---------------------------------------------------------------------------------------
// Pak files, trails and the warm engine
// ---------------------------------------------------------------------------------------

static const int kBlockShift = 21;                 // 2 MB blocks
static const uint64_t kBlock = 1ull << kBlockShift;
static inline uint32_t MakeKey(uint32_t file, uint32_t block) { return (file << 20) | (block & 0xFFFFF); }
static inline uint32_t KFile(uint32_t k) { return k >> 20; }
static inline uint32_t KBlock(uint32_t k) { return k & 0xFFFFF; }

struct PakFile {
    std::wstring name;      // relative to Content\Paks
    std::wstring path;
    uint64_t size = 0;
    uint64_t mtime = 0;
    uint32_t blocks = 0;
    std::vector<uint8_t> warm;   // per block: 1 warmed (or read by game) this session
    std::vector<uint8_t> seen;   // per block: touched by the game this session
};

static std::vector<PakFile> g_paks;
static SRWLOCK g_pakLock = SRWLOCK_INIT;      // guards warm/seen bitmaps + trail
static std::vector<std::vector<uint32_t>> g_trails;    // previous sessions, oldest first
static std::vector<uint32_t> g_trail;                   // this session
static std::unordered_multimap<uint32_t, std::pair<uint32_t, uint32_t>> g_index; // key -> (trail, pos)

// handle -> pak index for the game's open pak handles
static SRWLOCK g_hLock = SRWLOCK_INIT;
static std::vector<std::pair<HANDLE, int>> g_handles;
static volatile LONG g_handleCount = 0;

// queue of game reads for the worker
static SRWLOCK g_qLock = SRWLOCK_INIT;
static std::vector<uint32_t> g_readQ;
static HANDLE g_wake;
static volatile LONG64 g_gameReads, g_gameReadBytes, g_warmBytes, g_warmHits;
static volatile LONG g_lastGameReadMs;

static int FindPak(const wchar_t* path) {
    if (!path) return -1;
    size_t n = wcslen(path);
    if (n < 6) return -1;
    const wchar_t* ext = path + n - 5;
    if (_wcsicmp(ext, L".ucas") != 0) return -1;
    const wchar_t* base = wcsrchr(path, L'\\');
    const wchar_t* base2 = wcsrchr(path, L'/');
    if (base2 > base) base = base2;
    base = base ? base + 1 : path;
    for (size_t i = 0; i < g_paks.size(); i++) {
        const std::wstring& nm = g_paks[i].name;
        const wchar_t* b = wcsrchr(nm.c_str(), L'\\');
        b = b ? b + 1 : nm.c_str();
        if (_wcsicmp(b, base) == 0) return (int)i;
    }
    return -1;
}

static void ScanPaks() {
    std::wstring paks = PathJoin(g_gameRoot, L"Content\\Paks");
    std::vector<std::wstring> dirs = { L"" , L"~mods\\" };
    for (auto& sub : dirs) {
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((paks + L"\\" + sub + L"*.ucas").c_str(), &fd);
        if (f == INVALID_HANDLE_VALUE) continue;
        do {
            PakFile p;
            p.name = sub + fd.cFileName;
            p.path = paks + L"\\" + p.name;
            p.size = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            p.mtime = (uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
            p.blocks = (uint32_t)((p.size + kBlock - 1) >> kBlockShift);
            if (p.blocks == 0 || p.blocks > 0xFFFFF) continue;
            p.warm.assign(p.blocks, 0);
            p.seen.assign(p.blocks, 0);
            g_paks.push_back(std::move(p));
        } while (FindNextFileW(f, &fd) && g_paks.size() < 4000);
        FindClose(f);
    }
    uint64_t total = 0;
    for (auto& p : g_paks) total += p.size;
    Log(L"paks: %zu IoStore containers, %.1f GB", g_paks.size(), total / 1073741824.0);
}

// --- trail persistence ------------------------------------------------------------------

static std::wstring TrailPath() { return PathJoin(g_dir, L"VMTraversalFix.trails"); }

static void LoadTrails() {
    HANDLE h = CreateFileW(TrailPath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { Log(L"trails: none yet, learning this session"); return; }
    LARGE_INTEGER sz; GetFileSizeEx(h, &sz);
    std::vector<uint8_t> d((size_t)std::min<LONGLONG>(sz.QuadPart, 64 << 20));
    DWORD r = 0; ReadFile(h, d.data(), (DWORD)d.size(), &r, nullptr); CloseHandle(h);
    d.resize(r);
    size_t o = 0;
    auto rd = [&](void* p, size_t n) { if (o + n > d.size()) return false; memcpy(p, d.data() + o, n); o += n; return true; };
    uint32_t magic, ver, nfiles;
    if (!rd(&magic, 4) || magic != 0x46544D56 || !rd(&ver, 4) || ver != 1 || !rd(&nfiles, 4) || nfiles > 4000) { Log(L"trails: unreadable, starting fresh"); return; }
    std::vector<int> remap(nfiles, -1);
    for (uint32_t i = 0; i < nfiles; i++) {
        uint16_t len; if (!rd(&len, 2) || len > 512) return;
        std::wstring nm(len, L'\0'); if (!rd(nm.data(), len * 2)) return;
        uint64_t size, mtime; if (!rd(&size, 8) || !rd(&mtime, 8)) return;
        for (size_t k = 0; k < g_paks.size(); k++)
            if (_wcsicmp(g_paks[k].name.c_str(), nm.c_str()) == 0 && g_paks[k].size == size && g_paks[k].mtime == mtime) remap[i] = (int)k;
        if (remap[i] < 0) Log(L"trails: %ls changed (game update?), its blocks are relearned", nm.c_str());
    }
    uint32_t nt; if (!rd(&nt, 4) || nt > 64) return;
    for (uint32_t t = 0; t < nt; t++) {
        uint32_t n; if (!rd(&n, 4) || n > (1u << 22)) return;
        std::vector<uint32_t> tr; tr.reserve(n);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t k; if (!rd(&k, 4)) return;
            uint32_t f = KFile(k);
            if (f < nfiles && remap[f] >= 0 && KBlock(k) < g_paks[remap[f]].blocks) tr.push_back(MakeKey(remap[f], KBlock(k)));
        }
        if (!tr.empty()) g_trails.push_back(std::move(tr));
    }
    while ((int)g_trails.size() > g_cfg.MaxTrails - 1 && !g_trails.empty()) g_trails.erase(g_trails.begin());
    size_t total = 0;
    for (uint32_t t = 0; t < g_trails.size(); t++) {
        total += g_trails[t].size();
        for (uint32_t i = 0; i < g_trails[t].size(); i++) g_index.emplace(g_trails[t][i], std::make_pair(t, i));
    }
    Log(L"trails: %zu earlier sessions, %zu blocks (%.1f GB) learned", g_trails.size(), total, total * 2.0 / 1024.0);
}

static void SaveTrails() {
    if (!g_cfg.LearnTrails) return;
    std::vector<uint8_t> d;
    auto wr = [&](const void* p, size_t n) { const uint8_t* b = (const uint8_t*)p; d.insert(d.end(), b, b + n); };
    uint32_t magic = 0x46544D56, ver = 1, nf = (uint32_t)g_paks.size();
    wr(&magic, 4); wr(&ver, 4); wr(&nf, 4);
    for (auto& p : g_paks) {
        uint16_t len = (uint16_t)p.name.size(); wr(&len, 2); wr(p.name.data(), len * 2);
        wr(&p.size, 8); wr(&p.mtime, 8);
    }
    AcquireSRWLockShared(&g_pakLock);
    std::vector<std::vector<uint32_t>> all = g_trails;
    if (g_trail.size() >= 8) all.push_back(g_trail);
    ReleaseSRWLockShared(&g_pakLock);
    while ((int)all.size() > g_cfg.MaxTrails) all.erase(all.begin());
    uint32_t nt = (uint32_t)all.size(); wr(&nt, 4);
    for (auto& t : all) { uint32_t n = (uint32_t)t.size(); wr(&n, 4); wr(t.data(), n * 4); }
    std::wstring tmp = TrailPath() + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w; WriteFile(h, d.data(), (DWORD)d.size(), &w, nullptr); CloseHandle(h);
    MoveFileExW(tmp.c_str(), TrailPath().c_str(), MOVEFILE_REPLACE_EXISTING);
}

// --- warming ---------------------------------------------------------------------------

struct WarmCtx {
    std::vector<HANDLE> handles;   // own cached handles, one per pak
    uint8_t* buf = nullptr;
    bool lowPriority = true;
};
static WarmCtx g_bgCtx;

static uint64_t AvailRAMMB() {
    MEMORYSTATUSEX m{ sizeof(m) }; GlobalMemoryStatusEx(&m);
    return m.ullAvailPhys >> 20;
}

static void InitCtx(WarmCtx& c, bool low) {
    c.handles.assign(g_paks.size(), nullptr);
    c.buf = (uint8_t*)VirtualAlloc(nullptr, kBlock, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    c.lowPriority = low;
}

static void FreeCtx(WarmCtx& c) {
    for (HANDLE h : c.handles) if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    c.handles.clear();
    if (c.buf) VirtualFree(c.buf, 0, MEM_RELEASE);
    c.buf = nullptr;
}

static HANDLE WarmHandle(WarmCtx& c, uint32_t f) {
    if (c.handles[f]) return c.handles[f];
    HANDLE h = CreateFileW(g_paks[f].path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { c.handles[f] = INVALID_HANDLE_VALUE; return h; }
    if (c.lowPriority) {
        FILE_IO_PRIORITY_HINT_INFO hint{ IoPriorityHintLow };
        SetFileInformationByHandle(h, FileIoPriorityHintInfo, &hint, sizeof(hint));
    }
    c.handles[f] = h;
    return h;
}

// Reads one block into the Windows cache. Returns bytes read (0 if skipped).
static uint64_t WarmBlock(WarmCtx& c, uint32_t key) {
    uint32_t f = KFile(key), b = KBlock(key);
    if (f >= g_paks.size() || b >= g_paks[f].blocks) return 0;
    AcquireSRWLockExclusive(&g_pakLock);
    bool already = g_paks[f].warm[b] != 0;
    g_paks[f].warm[b] = 1;
    ReleaseSRWLockExclusive(&g_pakLock);
    if (already) return 0;
    HANDLE h = WarmHandle(c, f);
    if (h == INVALID_HANDLE_VALUE) return 0;
    uint64_t off = uint64_t(b) << kBlockShift;
    uint64_t len = std::min<uint64_t>(kBlock, g_paks[f].size - off);
    OVERLAPPED ov{}; ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD r = 0;
    ReadFile(h, c.buf, (DWORD)len, &r, &ov);
    InterlockedAdd64(&g_warmBytes, r);
    return r;
}
static uint64_t WarmBlock(uint32_t key) { return WarmBlock(g_bgCtx, key); }

static std::deque<uint32_t> g_predictQ;   // high priority (worker only)
static std::vector<uint32_t> g_preQ;      // startup preload, read before the menu
static volatile LONG64 g_prePos;
static HANDLE g_preloadDone;              // manual-reset event
static double g_preStart;
static size_t g_preLearned;
static volatile LONG g_preHoldOver;

static void OnGameTouch(uint32_t key) {
    uint32_t f = KFile(key), b = KBlock(key);
    bool fresh = false;
    AcquireSRWLockExclusive(&g_pakLock);
    if (!g_paks[f].seen[b]) {
        g_paks[f].seen[b] = 1;
        fresh = true;
        if (g_paks[f].warm[b]) InterlockedIncrement64(&g_warmHits);
        g_paks[f].warm[b] = 1;
        if (g_cfg.LearnTrails && g_trail.size() < (1u << 22)) g_trail.push_back(key);
    }
    ReleaseSRWLockExclusive(&g_pakLock);
    if (!fresh) return;
    // spatial read-ahead
    for (int i = 1; i <= g_cfg.ReadAheadBlocks; i++)
        if (b + i < g_paks[f].blocks) g_predictQ.push_back(MakeKey(f, b + i));
    // trail prediction: what came after this block in earlier sessions
    uint32_t budget = (uint32_t)std::max(0, g_cfg.LookaheadMB) / 2;
    auto range = g_index.equal_range(key);
    int occ = 0;
    for (auto it = range.first; it != range.second && occ < 3; ++it, ++occ) {
        const auto& tr = g_trails[it->second.first];
        uint32_t per = budget / 3 + 1;
        for (uint32_t i = it->second.second + 1, n = 0; i < tr.size() && n < per; i++, n++) g_predictQ.push_back(tr[i]);
    }
}

// Startup preload order: the learned set first (the end of the last session, where the save
// is, then boot/menu data, then what most sessions used), then every other block.
// 1.1: is the drive that holds the paks an SSD? (no seek penalty). Unknown -> treated as SSD.
static int PakDriveIsSSD() {
    if (g_paks.empty()) return -1;
    wchar_t vol[8] = L"\\\\.\\C:";
    const std::wstring& p = g_paks[0].path;
    if (p.size() < 2 || p[1] != L':') return -1;
    vol[4] = p[0];
    HANDLE h = CreateFileW(vol, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return -1;
    STORAGE_PROPERTY_QUERY q{}; q.PropertyId = StorageDeviceSeekPenaltyProperty; q.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR d{}; DWORD r = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &d, sizeof d, &r, nullptr);
    CloseHandle(h);
    if (!ok || r < sizeof d) return -1;
    return d.IncursSeekPenalty ? 0 : 1;
}

static void AutoPrewarmProfile() {
    if (!g_cfg.PrewarmAuto) return;
    uint64_t paksMB = 0; for (auto& p : g_paks) paksMB += p.size >> 20;
    MEMORYSTATUSEX m{ sizeof(m) }; GlobalMemoryStatusEx(&m);
    uint64_t ram = m.ullTotalPhys >> 20;
    int ssd = PakDriveIsSSD();
    SYSTEM_INFO si; GetSystemInfo(&si);
    int cpus = (int)si.dwNumberOfProcessors;
    bool fast = ssd != 0;
    // full preload only when everything fits with 16 GB to spare for Windows + the game
    g_cfg.FullWarm = (fast && ram >= paksMB + 16384) ? 1 : 0;
    // learned (most used) set: half of what is left after 12 GB, at most 6 GB
    long long learn = ram > 12288 ? (long long)(ram - 12288) / 2 : 512;
    if (learn > 6144) learn = 6144; if (learn < 512) learn = 512;
    g_cfg.StartupWarmMB = (int)learn;
    g_cfg.PreloadThreads = fast ? std::max(2, std::min(8, cpus / 2)) : 2;
    // hold the game before the menu only where it pays off quickly (SSD, 16 GB+)
    g_cfg.BlockBeforeMenu = (fast && ram >= 15000) ? 1 : 0;
    g_cfg.BlockTimeoutSec = 5;
    g_cfg.LookaheadMB = ram >= 15000 ? 384 : 128;
    if (ram < 12000) g_cfg.MinWorkingSetMB = std::min(g_cfg.MinWorkingSetMB, 2048);
    Log(L"preload auto: RAM %llu MB, disk %ls, %d CPU threads -> full %ls, learned set %d MB, %d threads, hold before menu %ls",
        (unsigned long long)ram, ssd == 1 ? L"SSD" : ssd == 0 ? L"HDD" : L"unknown (treated as SSD)", cpus,
        g_cfg.FullWarm ? L"on" : L"off", g_cfg.StartupWarmMB, g_cfg.PreloadThreads, g_cfg.BlockBeforeMenu ? L"on (max 5 s)" : L"off");
}

static void BuildPreloadQueue() {
    std::vector<uint32_t> learned;            // most important first
    std::unordered_set<uint32_t> in;
    auto pushL = [&](uint32_t k) { if (in.insert(k).second) learned.push_back(k); };
    if (!g_trails.empty()) {
        const auto& last = g_trails.back();
        size_t from = last.size() > 3072 ? last.size() - 3072 : 0;
        for (size_t i = last.size(); i-- > from;) pushL(last[i]);
        for (size_t i = 0; i < last.size() && i < 768; i++) pushL(last[i]);
        std::unordered_map<uint32_t, uint32_t> freq;
        for (auto& t : g_trails) for (auto k : t) freq[k]++;
        std::vector<std::pair<uint32_t, uint32_t>> v(freq.begin(), freq.end());
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
        for (auto& p : v) pushL(p.first);
    }
    uint64_t learnedMax = (uint64_t)std::max(0, g_cfg.StartupWarmMB) / 2;
    if (learned.size() > learnedMax) learned.resize((size_t)learnedMax);

    uint64_t total = 0; for (auto& p : g_paks) total += p.size >> 20;
    MEMORYSTATUSEX m{ sizeof(m) }; GlobalMemoryStatusEx(&m);
    uint64_t phys = m.ullTotalPhys >> 20;
    bool full = g_cfg.FullWarm == 1 || (g_cfg.FullWarm == 2 && phys >= total + 16384);
    Log(L"preload: RAM %llu MB, paks %llu MB, full preload %ls", (unsigned long long)phys, (unsigned long long)total, full ? L"on" : L"off (learned set only)");
    // learned set first (most important first): it is what the hold before the menu covers
    for (uint32_t k : learned) g_preQ.push_back(k);
    g_preLearned = learned.size();
    if (full) {
        std::unordered_set<uint32_t> ls(learned.begin(), learned.end());
        for (uint32_t f = 0; f < g_paks.size(); f++)
            for (uint32_t b = 0; b < g_paks[f].blocks; b++) {
                uint32_t k = MakeKey(f, b);
                if (!ls.count(k)) g_preQ.push_back(k);
            }
    }
    Log(L"preload: %zu blocks (%.1f GB), %zu of them learned from %zu earlier sessions",
        g_preQ.size(), g_preQ.size() * 2.0 / 1024.0, learned.size(), g_trails.size());
}

static DWORD WINAPI PreloadThread(void*) {
    WarmCtx c; InitCtx(c, false);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    bool low = false;
    for (;;) {
        if (g_preHoldOver && !low) {
            low = true;
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            FreeCtx(c); InitCtx(c, true);   // reopen handles with low I/O priority
        }
        if (low && (LONG)GetTickCount() - g_lastGameReadMs < 16) { Sleep(2); continue; }
        LONG64 i = InterlockedIncrement64(&g_prePos) - 1;
        if (i >= (LONG64)g_preQ.size()) break;
        WarmBlock(c, g_preQ[(size_t)i]);
    }
    FreeCtx(c);
    return 0;
}

static DWORD WINAPI PreloadMaster(void*) {
    g_preStart = Now();
    BuildPreloadQueue();
    int n = std::max(1, std::min(g_cfg.PreloadThreads, 16));
    std::vector<HANDLE> th;
    for (int i = 0; i < n && !g_preQ.empty(); i++) th.push_back(CreateThread(nullptr, 0, PreloadThread, nullptr, 0, nullptr));
    double lastLog = Now();
    for (HANDLE h : th) {
        while (WaitForSingleObject(h, 1000) == WAIT_TIMEOUT)
            if (Now() - lastLog >= 5) {
                lastLog = Now();
                Log(L"preload: %.1f of %.1f GB", std::min<LONG64>((LONG64)g_prePos, (LONG64)g_preQ.size()) * 2.0 / 1024.0, g_preQ.size() * 2.0 / 1024.0);
            }
        CloseHandle(h);
    }
    double dt = Now() - g_preStart;
    Log(L"preload: done, %.1f GB in %.1f s (%.0f MB/s)", g_warmBytes / 1073741824.0, dt, dt > 0 ? g_warmBytes / 1048576.0 / dt : 0.0);
    SetEvent(g_preloadDone);
    return 0;
}

// Called on the game's main thread the first time it reads its command line (WinMain,
// before the engine starts): hold it there until the preload is done, so the game reaches
// the menu with the paks already in RAM.
static void WaitForPreload() {
    if (!g_cfg.BlockBeforeMenu || !g_preloadDone) return;
    typedef BOOLEAN(NTAPI * IsLocked_t)(PRTL_CRITICAL_SECTION);
    auto isLocked = (IsLocked_t)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlIsCriticalSectionLockedByThread");
    auto peb = (uint8_t*)NtCurrentTeb()->ProcessEnvironmentBlock;
    auto loaderLock = *(PRTL_CRITICAL_SECTION*)(peb + 0x110);
    if (isLocked && loaderLock && isLocked(loaderLock)) { Log(L"preload: main thread holds the loader lock, not waiting"); return; }
    double t = Now();
    DWORD r = WaitForSingleObject(g_preloadDone, (DWORD)std::max(1, g_cfg.BlockTimeoutSec) * 1000);
    Log(L"preload: game held %.1f s before starting the engine, %.1f GB in RAM by then (learned set %.1f GB)%ls", Now() - t,
        g_warmBytes / 1073741824.0, g_preLearned * 2.0 / 1024.0, r == WAIT_TIMEOUT ? L"; the rest continues in the background" : L"");
    // after the hold, the remaining preload must not compete with the game's own reads
    g_preHoldOver = 1;
}

static volatile LONG g_stop;

static DWORD WINAPI WorkerThread(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    { typedef HRESULT(WINAPI* STD_t)(HANDLE, PCWSTR); auto f = (STD_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"); if (f) f(GetCurrentThread(), L"VMTraversalFix warm"); }
    InitCtx(g_bgCtx, true);
    double lastSave = Now(), lastStat = Now();
    std::vector<uint32_t> batch;
    while (!g_stop) {
        AcquireSRWLockExclusive(&g_qLock);
        batch.swap(g_readQ);
        ReleaseSRWLockExclusive(&g_qLock);
        for (uint32_t k : batch) OnGameTouch(k);
        batch.clear();

        // prediction: blocks needed soon (skipped quickly when the preload already has them)
        int n = 0;
        bool didWork = false;
        while (!g_predictQ.empty() && n < 16) {
            uint32_t k = g_predictQ.front(); g_predictQ.pop_front();
            if (WarmBlock(k)) n++;
            didWork = true;
        }
        if (g_predictQ.size() > 4096) g_predictQ.erase(g_predictQ.begin(), g_predictQ.end() - 2048);

        double t = Now();
        if (t - lastStat > 60) {
            lastStat = t;
            Log(L"stats: game pak reads %lld (%.0f MB), new blocks this session %zu, warm reads %.0f MB, game blocks already warm %lld, available RAM %llu MB",
                g_gameReads, g_gameReadBytes / 1048576.0, g_trail.size(), g_warmBytes / 1048576.0, g_warmHits, (unsigned long long)AvailRAMMB());
        }
        if (t - lastSave > 60) { lastSave = t; SaveTrails(); }
        if (!didWork) WaitForSingleObject(g_wake, 20);
    }
    return 0;
}

// ---------------------------------------------------------------------------------------
// IAT hooks (only file APIs, only in the game's own exe)
// ---------------------------------------------------------------------------------------

typedef HANDLE(WINAPI* CreateFileW_t)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HANDLE(WINAPI* CreateFile2_t)(LPCWSTR, DWORD, DWORD, DWORD, LPCREATEFILE2_EXTENDED_PARAMETERS);
typedef BOOL(WINAPI* ReadFile_t)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
typedef BOOL(WINAPI* ReadFileEx_t)(HANDLE, LPVOID, DWORD, LPOVERLAPPED, LPOVERLAPPED_COMPLETION_ROUTINE);
typedef BOOL(WINAPI* CloseHandle_t)(HANDLE);

static CreateFileW_t oCreateFileW;
static CreateFile2_t oCreateFile2;
static ReadFile_t oReadFile;
static ReadFileEx_t oReadFileEx;
static CloseHandle_t oCloseHandle;
static volatile LONG g_stripped, g_unbufSeen;

static void TrackHandle(HANDLE h, int pak) {
    if (h == INVALID_HANDLE_VALUE || pak < 0) return;
    AcquireSRWLockExclusive(&g_hLock);
    g_handles.emplace_back(h, pak);
    InterlockedExchange(&g_handleCount, (LONG)g_handles.size());
    ReleaseSRWLockExclusive(&g_hLock);
}

static int LookupHandle(HANDLE h) {
    if (g_handleCount == 0) return -1;
    int r = -1;
    AcquireSRWLockShared(&g_hLock);
    for (auto& e : g_handles) if (e.first == h) { r = e.second; break; }
    ReleaseSRWLockShared(&g_hLock);
    return r;
}

static DWORD FixFlags(int pak, DWORD flags, const wchar_t* name) {
    if (pak < 0) return flags;
    if (flags & FILE_FLAG_NO_BUFFERING) {
        if (InterlockedIncrement(&g_unbufSeen) <= 4) Log(L"io: game opens %ls unbuffered%ls", name, g_cfg.StripNoBuffering ? L" -> made cached" : L"");
        if (g_cfg.StripNoBuffering) { flags &= ~FILE_FLAG_NO_BUFFERING; InterlockedIncrement(&g_stripped); }
    }
    return flags;
}

static HANDLE WINAPI hkCreateFileW(LPCWSTR name, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    int pak = (acc & GENERIC_WRITE) ? -1 : FindPak(name);
    flags = FixFlags(pak, flags, name);
    HANDLE h = oCreateFileW(name, acc, share, sa, disp, flags, tmpl);
    TrackHandle(h, pak);
    return h;
}

static HANDLE WINAPI hkCreateFile2(LPCWSTR name, DWORD acc, DWORD share, DWORD disp, LPCREATEFILE2_EXTENDED_PARAMETERS p) {
    int pak = (acc & GENERIC_WRITE) ? -1 : FindPak(name);
    CREATEFILE2_EXTENDED_PARAMETERS copy;
    if (pak >= 0 && p) { copy = *p; copy.dwFileFlags = FixFlags(pak, copy.dwFileFlags, name); p = &copy; }
    HANDLE h = oCreateFile2(name, acc, share, disp, p);
    TrackHandle(h, pak);
    return h;
}

static void NoteRead(HANDLE h, DWORD len, LPOVERLAPPED ov) {
    int pak = LookupHandle(h);
    if (pak < 0) return;
    uint64_t off;
    if (ov) off = (uint64_t(ov->OffsetHigh) << 32) | ov->Offset;
    else { LARGE_INTEGER z{}, cur{}; SetFilePointerEx(h, z, &cur, FILE_CURRENT); off = cur.QuadPart; }
    InterlockedIncrement64(&g_gameReads);
    InterlockedAdd64(&g_gameReadBytes, len);
    g_lastGameReadMs = (LONG)GetTickCount();
    uint32_t b0 = (uint32_t)(off >> kBlockShift), b1 = (uint32_t)((off + (len ? len - 1 : 0)) >> kBlockShift);
    AcquireSRWLockExclusive(&g_qLock);
    for (uint32_t b = b0; b <= b1 && b < g_paks[pak].blocks; b++) g_readQ.push_back(MakeKey(pak, b));
    if (g_readQ.size() > 200000) g_readQ.erase(g_readQ.begin(), g_readQ.begin() + 100000);
    ReleaseSRWLockExclusive(&g_qLock);
    SetEvent(g_wake);
}

static BOOL WINAPI hkReadFile(HANDLE h, LPVOID buf, DWORD len, LPDWORD rd, LPOVERLAPPED ov) {
    NoteRead(h, len, ov);
    return oReadFile(h, buf, len, rd, ov);
}

static BOOL WINAPI hkReadFileEx(HANDLE h, LPVOID buf, DWORD len, LPOVERLAPPED ov, LPOVERLAPPED_COMPLETION_ROUTINE cr) {
    NoteRead(h, len, ov);
    return oReadFileEx(h, buf, len, ov, cr);
}

static BOOL WINAPI hkCloseHandle(HANDLE h) {
    if (g_handleCount) {
        AcquireSRWLockExclusive(&g_hLock);
        for (size_t i = 0; i < g_handles.size(); i++)
            if (g_handles[i].first == h) { g_handles[i] = g_handles.back(); g_handles.pop_back(); break; }
        InterlockedExchange(&g_handleCount, (LONG)g_handles.size());
        ReleaseSRWLockExclusive(&g_hLock);
    }
    return oCloseHandle(h);
}

// Patch every import of `func` in `mod` (any DLL name: kernel32, kernelbase, api-ms-win-*).
static int PatchIAT(HMODULE mod, const char* func, void* hook, void** orig) {
    auto base = (uint8_t*)mod;
    auto dos = (IMAGE_DOS_HEADER*)base;
    auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    int patched = 0;
    for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++) {
        const char* dll = (const char*)(base + imp->Name);
        if (_strnicmp(dll, "kernel32", 8) && _strnicmp(dll, "kernelbase", 10) && _strnicmp(dll, "api-ms-win-core-file", 20) &&
            _strnicmp(dll, "api-ms-win-core-handle", 22) && _strnicmp(dll, "api-ms-win-core-processenvironment", 34) &&
            _strnicmp(dll, "api-ms-win-core-memory", 22) && _strnicmp(dll, "user32", 6))
            continue;
        if (!imp->OriginalFirstThunk) continue;
        auto names = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
        auto iat = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, func) != 0) continue;
            DWORD old;
            if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) continue;
            if (!*orig) *orig = (void*)iat->u1.Function;   // chain whatever was there (another mod's hook included)
            iat->u1.Function = (ULONG_PTR)hook;
            VirtualProtect(&iat->u1.Function, sizeof(void*), old, &old);
            patched++;
        }
    }
    return patched;
}

static void InstallHooks() {
    HMODULE exe = GetModuleHandleW(nullptr);
    int a = PatchIAT(exe, "CreateFileW", (void*)hkCreateFileW, (void**)&oCreateFileW);
    int b = PatchIAT(exe, "CreateFile2", (void*)hkCreateFile2, (void**)&oCreateFile2);
    int c = PatchIAT(exe, "ReadFile", (void*)hkReadFile, (void**)&oReadFile);
    int d = PatchIAT(exe, "ReadFileEx", (void*)hkReadFileEx, (void**)&oReadFileEx);
    int e = 0;
    if (c || d) e = PatchIAT(exe, "CloseHandle", (void*)hkCloseHandle, (void**)&oCloseHandle);
    if (!oCloseHandle && e == 0 && (c || d)) {
        // without CloseHandle tracking a reused handle value could be misattributed; stay passive
        Log(L"io: CloseHandle not imported by name; learning disabled");
    }
    Log(L"io: file hooks in the game exe: CreateFileW %d, CreateFile2 %d, ReadFile %d, ReadFileEx %d, CloseHandle %d", a, b, c, d, e);
}


// ---------------------------------------------------------------------------------------
// Crash fix: Blueprint calls to a function that failed to link (null UFunction)
// ---------------------------------------------------------------------------------------
// Build 1.009 (Steam build 27271468): BP_MainMenuHUD's ubergraph calls, via EX_FinalFunction,
// a NewGamePlusSubsystem function that the exe doesn't have, so the linker leaves a null
// UFunction in the bytecode and UObject::CallFunction dereferences it (Function->FunctionFlags).
// The hook makes such a call a no-op: its parameter expressions are evaluated (so the
// bytecode stays in step) and the call is skipped. Calls with a real function are untouched.

typedef void(__fastcall* NativeFn)(void* ctx, uint8_t* stack, void* result);
typedef void(__fastcall* CallFunction_t)(void* self, uint8_t* stack, void* result, void* function);
static CallFunction_t oCallFunction;
static NativeFn* g_natives;
static volatile LONG g_nullCalls;

static const int kFrameObject = 0x18, kFrameCode = 0x20, kFrameNode = 0x10;
static const uint8_t EX_EndFunctionParms = 0x16;

static void __fastcall hkCallFunction(void* self, uint8_t* stack, void* result, void* function) {
    if (function) { oCallFunction(self, stack, result, function); return; }
    uint8_t** code = (uint8_t**)(stack + kFrameCode);
    void* object = *(void**)(stack + kFrameObject);
    alignas(16) uint8_t scratch[2048];
    int n = 0;
    while (**code != EX_EndFunctionParms && n++ < 64) {
        memset(scratch, 0, sizeof scratch);
        uint8_t op = *(*code)++;
        g_natives[op](object, stack, scratch);
    }
    if (**code == EX_EndFunctionParms) (*code)++;
    LONG c = InterlockedIncrement(&g_nullCalls);
    if (c <= 20)
        Log(L"crashfix: skipped a Blueprint call to a missing function (BP function %p, object %p, %d params), #%ld",
            *(void**)(stack + kFrameNode), object, n, c);
}

static uint8_t* FindPattern(uint8_t* from, size_t len, const int* pat, size_t plen) {
    for (size_t i = 0; i + plen <= len; i++) {
        size_t k = 0;
        for (; k < plen; k++) if (pat[k] >= 0 && from[i + k] != (uint8_t)pat[k]) break;
        if (k == plen) return from + i;
    }
    return nullptr;
}

static void InstallCrashFix() {
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    uint8_t* text = nullptr; size_t textLen = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (memcmp(sec[i].Name, ".text", 5) == 0) { text = base + sec[i].VirtualAddress; textLen = sec[i].Misc.VirtualSize; break; }
    if (!text) { Log(L"crashfix: no .text"); return; }
    // UObject::CallFunction prologue up to "mov eax,[r9+0B0h]; mov rbx,r8"
    static const int pat[] = { 0x40,0x55,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57,0x48,0x83,0xEC,0x70,0x48,0x8D,0x6C,0x24,0x30,
        0x48,0x89,0x5D,0x70,0x48,0x89,0x75,0x78,0x48,0x89,0xBD,0x80,0x00,0x00,0x00,0x48,0x8B,0x05,-1,-1,-1,-1,0x48,0x33,0xC5,
        0x48,0x89,0x45,0x30,0x41,0x8B,0x81,0xB0,0x00,0x00,0x00,0x49,0x8B,0xD8 };
    uint8_t* fn = FindPattern(text, textLen, pat, sizeof(pat) / sizeof(pat[0]));
    if (!fn) { Log(L"crashfix: UObject::CallFunction not found (game updated?), fix not applied"); return; }
    // GNatives: "lea r13,[rip+X]" ... "mov r9,[r13+rcx*8]" inside the same function
    static const int lea[] = { 0x4C,0x8D,0x2D,-1,-1,-1,-1 };
    uint8_t* l = FindPattern(fn, 0x300, lea, 7);
    static const int use[] = { 0x4D,0x8B,0x4C,0xCD,0x00 };
    if (!l || !FindPattern(l, 0x80, use, 5)) { Log(L"crashfix: GNatives not found, fix not applied"); return; }
    g_natives = (NativeFn*)(l + 7 + *(int32_t*)(l + 3));

    // trampoline: the 14 prologue bytes (push rbp/r12-r15, sub rsp,70h; position independent) + jmp back
    auto tramp = (uint8_t*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return;
    memcpy(tramp, fn, 14);
    tramp[14] = 0xFF; tramp[15] = 0x25; *(uint32_t*)(tramp + 16) = 0; *(uint64_t*)(tramp + 20) = (uint64_t)(fn + 14);
    oCallFunction = (CallFunction_t)tramp;
    DWORD old;
    VirtualProtect(fn, 14, PAGE_EXECUTE_READWRITE, &old);
    uint8_t jmp[14] = { 0xFF,0x25,0,0,0,0 };
    *(uint64_t*)(jmp + 6) = (uint64_t)&hkCallFunction;
    memcpy(fn, jmp, 14);
    VirtualProtect(fn, 14, old, &old);
    FlushInstructionCache(GetCurrentProcess(), fn, 14);
    Log(L"crashfix: null-function guard on UObject::CallFunction at exe+0x%llX (GNatives exe+0x%llX)",
        (unsigned long long)(fn - base), (unsigned long long)((uint8_t*)g_natives - base));
}


// ---------------------------------------------------------------------------------------
// 1.8 extras taken from the other game fixes on this PC (no D3D/DXGI/PSO hooks)
// ---------------------------------------------------------------------------------------

static DWORD g_mainTid;
static bool g_safeMode;

// FreeAsync (Jedi Fallen Order fix idea, used by the RoboCop/Hellraiser/Stellar Blade fixes):
// releasing big blocks back to Windows can take milliseconds on the game/render thread.
// The release is queued and done on a background thread; the caller gets TRUE at once.
typedef BOOL(WINAPI* VirtualFree_t)(LPVOID, SIZE_T, DWORD);
static VirtualFree_t oVirtualFree;
static SRWLOCK g_freeLock = SRWLOCK_INIT;
static std::vector<std::pair<void*, SIZE_T>> g_freeQ;
static volatile LONG64 g_freePendingBytes, g_freeCount, g_freeBytes;
static HANDLE g_freeWake;

static BOOL WINAPI hkVirtualFree(LPVOID addr, SIZE_T size, DWORD type) {
    if (addr && size == 0 && type == MEM_RELEASE) {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(addr, &mbi, sizeof mbi) && mbi.AllocationBase == addr && mbi.BaseAddress == addr &&
            mbi.RegionSize >= ((SIZE_T)g_cfg.FreeAsyncMinMB << 20) &&
            g_freePendingBytes + (LONG64)mbi.RegionSize <= ((LONG64)g_cfg.FreeAsyncMaxPendingMB << 20)) {
            AcquireSRWLockExclusive(&g_freeLock);
            g_freeQ.emplace_back(addr, mbi.RegionSize);
            ReleaseSRWLockExclusive(&g_freeLock);
            InterlockedAdd64(&g_freePendingBytes, (LONG64)mbi.RegionSize);
            SetEvent(g_freeWake);
            return TRUE;
        }
    }
    return oVirtualFree(addr, size, type);
}

static DWORD WINAPI FreeThread(void*) {
    { typedef HRESULT(WINAPI* STD_t)(HANDLE, PCWSTR); auto f = (STD_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"); if (f) f(GetCurrentThread(), L"VMTraversalFix free"); }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::vector<std::pair<void*, SIZE_T>> batch;
    for (;;) {
        WaitForSingleObject(g_freeWake, 50);
        AcquireSRWLockExclusive(&g_freeLock);
        batch.swap(g_freeQ);
        ReleaseSRWLockExclusive(&g_freeLock);
        for (auto& b : batch) {
            oVirtualFree(b.first, 0, MEM_RELEASE);
            InterlockedAdd64(&g_freePendingBytes, -(LONG64)b.second);
            InterlockedIncrement64(&g_freeCount);
            InterlockedAdd64(&g_freeBytes, (LONG64)b.second);
        }
        batch.clear();
    }
}

static void InstallFreeAsync() {
    g_freeWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE t = CreateThread(nullptr, 0, FreeThread, nullptr, 0, nullptr);
    if (!t) { Log(L"free async: thread failed, off"); return; }
    CloseHandle(t);
    int n = PatchIAT(GetModuleHandleW(nullptr), "VirtualFree", (void*)hkVirtualFree, (void**)&oVirtualFree);
    if (!oVirtualFree) oVirtualFree = VirtualFree;
    Log(L"free async: %d VirtualFree import(s) in the exe redirected (blocks >= %d MB released in the background, max %d MB pending)",
        n, g_cfg.FreeAsyncMinMB, g_cfg.FreeAsyncMaxPendingMB);
}

static void ApplyWorkingSet() {
    if (g_cfg.MinWorkingSetMB <= 0) return;
    MEMORYSTATUSEX ms{ sizeof ms }; GlobalMemoryStatusEx(&ms);
    SIZE_T cap = (SIZE_T)(ms.ullTotalPhys / 4);
    SIZE_T mn = std::min((SIZE_T)g_cfg.MinWorkingSetMB << 20, cap);
    SIZE_T mx = std::max(mn * 2, (SIZE_T)(ms.ullTotalPhys / 2));
    BOOL ok = SetProcessWorkingSetSizeEx(GetCurrentProcess(), mn, mx, QUOTA_LIMITS_HARDWS_MIN_DISABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE);
    Log(L"frametime: minimum working set %llu MB (RAM %llu MB): %ls (err %lu)", (unsigned long long)(mn >> 20),
        (unsigned long long)(ms.ullTotalPhys >> 20), ok ? L"ok" : L"failed", ok ? 0ul : GetLastError());
}

// GameThread (the exe's main thread), RenderThread*, RHIThread, RHISubmissionThread -> above normal.
static int RaiseEngineThreads() {
    typedef HRESULT(WINAPI* GTD_t)(HANDLE, PWSTR*);
    static auto gtd = (GTD_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te{ sizeof te };
    DWORD pid = GetCurrentProcessId();
    int raised = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!th) continue;
        bool want = te.th32ThreadID == g_mainTid;
        if (!want && gtd) {
            PWSTR name = nullptr;
            if (SUCCEEDED(gtd(th, &name)) && name) {
                want = !wcscmp(name, L"GameThread") || !wcsncmp(name, L"RenderThread", 12) || !wcscmp(name, L"RHIThread") || !wcscmp(name, L"RHISubmissionThread");
                LocalFree(name);
            }
        }
        if (want) {
            int cur = GetThreadPriority(th);
            if (cur != THREAD_PRIORITY_ERROR_RETURN && cur < THREAD_PRIORITY_ABOVE_NORMAL &&
                SetThreadPriority(th, THREAD_PRIORITY_ABOVE_NORMAL)) raised++;
        }
        CloseHandle(th);
    }
    CloseHandle(snap);
    return raised;
}


// 1.9: read back cvars whose storage is a plain static in this exact build (build 27271468,
// TimeDateStamp 0xB6FE1EC0, SizeOfImage 0xBAB2000), log whether the command line took, and
// write our value directly when it didn't (only while the value is still the engine default).
static bool g_adaptiveOn, g_ultraPlus;
static volatile LONG g_profReqSeq; static double g_profReqAt, g_profReqMs;   // hitch -> profiler
static volatile bool g_gcHeld;
static bool g_renderAdaptOn; static LONG g_renderFull, g_renderLimited;
struct KnownCVar { const char* name; uint32_t rva; bool isFloat; uint32_t defBits; bool early; };
static const KnownCVar kKnown[] = {
    { "s.AsyncLoadingTimeLimit", 0xaa6b71c, true, 0x40A00000, true },
    { "s.LevelStreamingActorsUpdateTimeLimit", 0xaa6b724, true, 0x40A00000, true },
    { "s.ForceGCAfterLevelStreamedOut", 0xaa6b740, false, 1, true },
    { "s.LevelStreamingAddPrimitiveGranularity", 0xaa6b730, false, 120, true },
    { "gc.TimeBetweenPurgingPendingKillObjects", 0xaaa0110, true, 0x42700000, true },
    { "r.RDG.TransientAllocator", 0xaa24380, false, 1, true },
    { "r.Shadow.MaxNumPointShadowCacheUpdatesPerFrame", 0xaa16bc8, false, 0xFFFFFFFF, false },  // probe for the command line
    { "r.LumenScene.SurfaceCache.CardCapturesPerFrame", 0xaa12d30, false, 300, true },
    { "r.Nanite.Streaming.MaxPageInstallsPerFrame", 0xaa96bd0, false, 128, true },
    { "s.IoDispatcherDecompressionWorkerCount", 0xa9d2048, false, 4, true },   // read only at startup
    // 1.15.1: the 1.15 early writes (Nanite root pages, registration/EndPlay granularity) are gone:
    // 1.15 hit a FATAL ERROR at startup. Those cvars now reach the engine only through Ultra+ at runtime.
};

static bool InKnownTable(const char* n) { for (auto& k : kKnown) if (!strcmp(k.name, n)) return true; return false; }
// 1.1.2: the addresses in this file are those of build 27271468 (TimeDateStamp 0xB6FE1EC0). The
// 2026-12-18 patch (TimeDateStamp 0x1DB68DB6, SizeOfImage 0xBAB5000) moved them: each one was
// re-resolved offline from the same registration code / instruction bytes and is mapped here.
// An exe that is neither build gets none of the direct writes or code patches (safe fallback).
struct RvaPair { uint32_t from, to; };
static const RvaPair kRva20261218[] = {
    { 0x02f6589e, 0x02f6607e },   // FRDGBufferPool::TickPoolElements cmp eax,1Eh (9 bytes match)
    { 0x02f658a7, 0x02f66087 },   //   its free path (after the cmp/jbe)
    { 0x02f65939, 0x02f66119 },   //   its keep branch (jbe target)
    { 0x0a9d2044, 0x0a9d4044 },   // s.IoDispatcherBufferMemoryMB
    { 0x0a9d2048, 0x0a9d4048 },   // s.IoDispatcherDecompressionWorkerCount
    { 0x0a9ddfb8, 0x0a9dffb8 },   // gc.AllowParallelGC
    { 0x0a9ddfdc, 0x0a9dffdc },   // gc.IncrementalBeginDestroyEnabled
    { 0x0a9ddfe4, 0x0a9dffe4 },   // gc.IncrementalReachabilityTimeLimit
    { 0x0aa0fca8, 0x0aa11ca8 },   // RHI.TransientAllocator.BufferCacheSize
    { 0x0aa0fcac, 0x0aa11cac },   // RHI.TransientAllocator.TextureCacheSize
    { 0x0aa0fcb0, 0x0aa11cb0 },   // RHI.TransientAllocator.GarbageCollectLatency
    { 0x0aa12d30, 0x0aa14d30 },   // r.LumenScene.SurfaceCache.CardCapturesPerFrame
    { 0x0aa16095, 0x0aa18095 },   // r.SceneCapture.CubeSinglePass
    { 0x0aa16bc8, 0x0aa18bc8 },   // r.Shadow.MaxNumPointShadowCacheUpdatesPerFrame
    { 0x0aa16bcc, 0x0aa18bcc },   // r.Shadow.MaxNumSpotShadowCacheUpdatesPerFrame
    { 0x0aa18c30, 0x0aa1ac30 },   // d3d12.PoolAllocator.ReadOnlyTextureVRAMPoolSize
    { 0x0aa22628, 0x0aa24628 },   // r.pso.EnableAsyncCacheConsolidation
    { 0x0aa24380, 0x0aa26380 },   // r.RDG.TransientAllocator
    { 0x0aa24388, 0x0aa26388 },   // r.RDG.TransientExtractedResources
    { 0x0aa248d0, 0x0aa268d0 },   // GRenderTargetPool
    { 0x0aa26b00, 0x0aa28b00 },   // grass.CullDistanceScale
    { 0x0aa6b718, 0x0aa6d718 },   // s.UseBackgroundLevelStreaming
    { 0x0aa6b71c, 0x0aa6d71c },   // s.AsyncLoadingTimeLimit
    { 0x0aa6b720, 0x0aa6d720 },   // s.PriorityAsyncLoadingExtraTime
    { 0x0aa6b724, 0x0aa6d724 },   // s.LevelStreamingActorsUpdateTimeLimit
    { 0x0aa6b728, 0x0aa6d728 },   // s.PriorityLevelStreamingActorsUpdateExtraTime
    { 0x0aa6b72c, 0x0aa6d72c },   // s.LevelStreamingComponentsRegistrationGranularity
    { 0x0aa6b730, 0x0aa6d730 },   // s.LevelStreamingAddPrimitiveGranularity
    { 0x0aa6b734, 0x0aa6d734 },   // s.LevelStreamingComponentsUnregistrationGranularity
    { 0x0aa6b73c, 0x0aa6d73c },   // s.UnregisterComponentsTimeLimit
    { 0x0aa6b740, 0x0aa6d740 },   // s.ForceGCAfterLevelStreamedOut
    { 0x0aa6b744, 0x0aa6d744 },   // s.ContinuouslyIncrementalGCWhileLevelsPendingPurge
    { 0x0aa96bb8, 0x0aa98bb8 },   // r.Nanite.Streaming.StreamingPoolSize
    { 0x0aa96bbc, 0x0aa98bbc },   // r.Nanite.Streaming.NumInitialRootPages
    { 0x0aa96bc8, 0x0aa98bc8 },   // r.Nanite.Streaming.MaxPendingPages
    { 0x0aa96bd0, 0x0aa98bd0 },   // r.Nanite.Streaming.MaxPageInstallsPerFrame
    { 0x0aaa0110, 0x0aaa2110 },   // gc.TimeBetweenPurgingPendingKillObjects
    { 0x0aaa0124, 0x0aaa2124 },   // gc.IncrementalGCTimePerFrame
    { 0x0ac2fce8, 0x0ac31d68 },   // r.SceneColorFringeQuality
    { 0x0ac2fd48, 0x0ac31dc8 },   // r.MotionBlurQuality
    { 0x0ac2ff58, 0x0ac31fd8 },   // r.RenderTargetPoolMin
    { 0x0ac2ff70, 0x0ac31ff0 },   // t.IdleWhenNotForeground
    { 0x0ac2ffb8, 0x0ac32038 },   // r.MaxAnisotropy
    { 0x0ac300c0, 0x0ac32140 },   // r.ViewDistanceScale
    { 0x0ad39d04, 0x0ad3bd84 },   // gc.FlushStreamingOnGC
    { 0x0ad39e1c, 0x0ad3be9c },   // gc.AllowIncrementalReachability
    { 0x0ad39e20, 0x0ad3bea0 },   // gc.AllowIncrementalGather
    { 0x0ad71bb0, 0x0ad73c30 },   // r.GPUCrashDebugging.Aftermath
    { 0x0ad71bc8, 0x0ad73c48 },   // r.GPUCrashDebugging.Aftermath.Markers
    { 0x0ad71be0, 0x0ad73c60 },   // r.GPUCrashDebugging.Aftermath.Callstack
    { 0x0ad71bf8, 0x0ad73c78 },   // r.GPUCrashDebugging.Aftermath.ResourceTracking
    { 0x0ad71c28, 0x0ad73ca8 },   // r.GPUCrashDebugging.Aftermath.TrackAll
    { 0x0ad71c40, 0x0ad73cc0 },   // r.GPUCrashDebugging.Aftermath.ShaderRegistration
    { 0x0ae085f0, 0x0ae0a670 },   // r.SkyLight.RealTimeReflectionCapture.TimeSlice
    { 0x0ae08608, 0x0ae0a688 },   // r.SkyLight.RealTimeReflectionCapture.TimeSlice.SkyCloudCubeFacePerFrame
    { 0x0ae100e8, 0x0ae12168 },   // r.FilmGrain
    { 0x0ae10910, 0x0ae12990 },   // r.SceneRenderTargetResizeMethod
    { 0x0ae115a8, 0x0ae13628 },   // r.StaticMeshLODDistanceScale
    { 0x0ae2e1c8, 0x0ae30248 },   // r.Shadow.Virtual.MaxPhysicalPages
    { 0x0ae409e8, 0x0ae42a68 },   // d3d12.PoolAllocator.RTUAVTextureVRAMPoolSize
    { 0x0ae409ec, 0x0ae42a6c },   // d3d12.PoolAllocator.RTUAVTextureMaxAllocationSize
    { 0x0ae40a20, 0x0ae42aa0 },   // D3D12.ResidencyManagement
    { 0x0ae41344, 0x0ae433c4 },   // D3D12.AdjustTexturePoolSizeBasedOnBudget
    { 0x0ae4d840, 0x0ae4f8c0 },   // r.pso.evictiontime
    { 0x0ae4e3a8, 0x0ae50428 },   // r.GPUCrashDebugging
    { 0x0ae4e3c0, 0x0ae50440 },   // r.GPUCrashDebugging.Breadcrumbs
    { 0x0ae604b8, 0x0ae62538 },   // cached TConsoleVariableData<int>* of r.RenderTargetPoolMin
    { 0x0ae97774, 0x0ae997f4 },   // s.AsyncLoadingUseFullTimeLimit
    { 0x0ae97778, 0x0ae997f8 },   // s.LevelStreamingRouteActorEndPlayForRemoveFromWorldGranularity
    { 0x0ae9fa18, 0x0aea1a98 },   // foliage.DitheredLOD
    { 0x0aebb140, 0x0aebd1c0 },   // r.DefaultFeature.MotionBlur
    { 0x0aebb1d0, 0x0aebd250 },   // r.MotionBlur.Max
    { 0x0aebb200, 0x0aebd280 },   // r.SceneColorFringe.Max
    { 0x0aec2518, 0x0aec4598 },   // r.Streaming.AllowParallelStreamingRenderAssets
    { 0x0aec2888, 0x0aec4908 },   // r.Streaming.OverlapAssetAndLevelTicks
    { 0x0aec2950, 0x0aec49d0 },   // r.Streaming.AmortizeCPUToGPUCopy
    { 0x0aec2968, 0x0aec49e8 },   // r.Streaming.MaxNumTexturesToStreamPerFrame
    { 0x0aec2980, 0x0aec4a00 },   // r.Streaming.UseBackgroundThreadPool
    { 0x0aec3268, 0x0aec52e8 },   // r.Streaming.UseFixedPoolSize
    { 0x0aec3280, 0x0aec5300 },   // r.Streaming.PoolSize
    { 0x0aec32c8, 0x0aec5348 },   // r.Streaming.MaxTempMemoryAllowed
    { 0x0aec32e0, 0x0aec5360 },   // r.Streaming.DropMips
    { 0x0aec3340, 0x0aec53c0 },   // r.Streaming.HiddenPrimitiveScale
    { 0x0aec33d0, 0x0aec5450 },   // r.Streaming.LimitPoolSizeToVRAM
    { 0x0aec34a8, 0x0aec5528 },   // r.Streaming.FramesForFullUpdate
    { 0x0aec7050, 0x0aec90d0 },   // r.VT.MaxUploadsPerFrame
    { 0x0aec8f40, 0x0aecafc0 },   // wp.Runtime.HLOD.WarmupEnabled
    { 0x0aec8f58, 0x0aecafd8 },   // wp.Runtime.HLOD.WarmupVT
    { 0x0aec8f70, 0x0aecaff0 },   // wp.Runtime.HLOD.WarmupNanite
    { 0x0aec8f88, 0x0aecb008 },   // wp.Runtime.HLOD.WarmupNumFrames
    { 0x0aeca628, 0x0aecc6a8 },   // t.MaxFPS
};
static int DetectBuild() {
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    uint32_t ts = nt->FileHeader.TimeDateStamp, sz = nt->OptionalHeader.SizeOfImage;
    if (ts == 0xB6FE1EC0 && sz == 0xBAB2000) return 1;   // 1.009, Steam build 27271468
    if (ts == 0x1DB68DB6 && sz == 0xBAB5000) return 2;   // patch of 2026-12-18
    return 0;
}
static int Build() { static int b = DetectBuild(); return b; }
static bool KnownBuild() { return Build() != 0; }
static const wchar_t* BuildName() { return Build() == 1 ? L"27271468" : Build() == 2 ? L"2026-12-18" : L"unknown"; }
static uint32_t MapRva(uint32_t rva) {
    if (Build() != 2) return rva;
    for (auto& p : kRva20261218) if (p.from == rva) return p.to;
    return 0;
}
// address in the running exe of a build-27271468 RVA; an RVA without a mapping gives a zeroed
// scratch buffer (code checks fail, cached pointers read null) instead of random exe memory
static uint8_t* At(uint32_t rva) {
    uint32_t m = MapRva(rva);
    static uint8_t dummy[64];
    if (!m) return dummy;
    return (uint8_t*)GetModuleHandleW(nullptr) + m;
}

static bool OurValue(const char* name, std::string& out) {
    std::string key = std::string(name) + "=";
    size_t p = 0;
    while ((p = g_cvarBody.find(key, p)) != std::string::npos) {
        if (p == 0 || g_cvarBody[p - 1] == '\n') {
            size_t e = g_cvarBody.find("\r\n", p);
            out = g_cvarBody.substr(p + key.size(), e == std::string::npos ? std::string::npos : e - p - key.size());
            return true;
        }
        p++;
    }
    return false;
}

static bool ParseWant(const KnownCVar& k, uint32_t& want) {
    std::string ours;
    if (!OurValue(k.name, ours)) return false;
    if (k.isFloat) { float f = (float)atof(ours.c_str()); memcpy(&want, &f, 4); }
    else want = (uint32_t)atol(ours.c_str());
    return true;
}

// Before the engine starts: write the values straight into the statics, so they hold even if the
// command line override is ignored, and the startup-only ones (IoDispatcher workers) count too.
static void EarlyWriteCVars() {
    if (!g_cfg.DirectApply || !KnownBuild()) return;
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    int n = 0;
    for (auto& k : kKnown) {
        uint32_t want;
        if (!k.early || !ParseWant(k, want)) continue;
        if (!g_cfg.AdaptiveShadows && k.rva == 0xaa96bd0) continue;   // Nanite installs stay at the game's value
        volatile uint32_t* p = (volatile uint32_t*)At(k.rva);
        DWORD old;
        if (*p == k.defBits && VirtualProtect((void*)p, 4, PAGE_READWRITE, &old)) {
            *p = want; n++;
            if (old != PAGE_READWRITE) VirtualProtect((void*)p, 4, old, &old);
        }
    }
    Log(L"cvars direct: %d engine settings written before the engine starts (build %ls)", n, BuildName());
}

// 1.16: camera-turn stutters. With r.RDG.TransientAllocator=0 every render-graph texture and buffer
// comes from a pool. FRDGBufferPool::TickPoolElements (exe+0x2F65810) frees a buffer after 30
// unused frames (0.25 s at 120 fps), so turning away and back re-creates the buffers of effects
// that were out of view (SCSKiller log: "UAV buffer 6, UAV texture 8, zeroed texture 9", 12-40 ms
// of creates). The 'cmp eax,30 / jbe keep' is redirected to a stub with a larger limit.
// Ultra+ already raises the render target pool's own limit (2 -> 120 frames).
static void PatchRDGBufferPool() {
    if (g_cfg.KeepRDGBuffersFrames <= 30 || !KnownBuild()) return;
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    uint8_t* site = At(0x2F6589E);
    static const uint8_t expect[9] = { 0x83, 0xF8, 0x1E, 0x0F, 0x86, 0x92, 0x00, 0x00, 0x00 };
    if (memcmp(site, expect, 9) != 0) { Log(L"rdg pool: code at exe+0x2F6589E differs, not patched"); return; }
    // a stub page within +-2 GB of the exe
    uint8_t* stub = nullptr;
    for (uintptr_t a = ((uintptr_t)base - 0x10000) & ~(uintptr_t)0xFFFF; a > (uintptr_t)base - 0x70000000; a -= 0x10000) {
        stub = (uint8_t*)VirtualAlloc((void*)a, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (stub) break;
    }
    if (!stub) { Log(L"rdg pool: no stub memory near the exe, not patched"); return; }
    uint8_t* keep = At(0x2F65939); uint8_t* back = At(0x2F658A7);
    uint32_t n = (uint32_t)std::min(g_cfg.KeepRDGBuffersFrames, 100000);
    uint8_t* q = stub;
    *q++ = 0x3D; memcpy(q, &n, 4); q += 4;                                           // cmp eax, n
    *q++ = 0x0F; *q++ = 0x86; int32_t r1 = (int32_t)(keep - (q + 4)); memcpy(q, &r1, 4); q += 4;   // jbe keep
    *q++ = 0xE9; int32_t r2 = (int32_t)(back - (q + 4)); memcpy(q, &r2, 4); q += 4;   // jmp back (free it)
    FlushInstructionCache(GetCurrentProcess(), stub, q - stub);
    DWORD old;
    if (!VirtualProtect(site, 9, PAGE_EXECUTE_READWRITE, &old)) { Log(L"rdg pool: VirtualProtect failed"); return; }
    uint8_t patch[9] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90 };
    int32_t r0 = (int32_t)(stub - (site + 5)); memcpy(patch + 1, &r0, 4);
    memcpy(site, patch, 9);
    VirtualProtect(site, 9, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 9);
    Log(L"rdg pool: unused render-graph buffers kept %u frames instead of 30 (exe+0x2F6589E -> stub %p)", n, stub);
}

// r.RenderTargetPoolMin: no command line / Engine.ini route works and Ultra+ doesn't set it. The
// render target pool reads it through a cached TConsoleVariableData<int>* (exe+0xAE604B8, set on
// its first tick): write both shadow values (game thread, render thread).
static void ApplyRTPoolMin() {
    static int tries = 0;
    if (!KnownBuild() || tries >= 3) return;
    std::string ours; if (!OurValue("r.RenderTargetPoolMin", ours)) return;
    int want = atoi(ours.c_str());
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    volatile int32_t* d = *(volatile int32_t**)At(0xAE604B8);
    if (!d) return;
    int cur0 = d[0], cur1 = d[1];
    if (cur1 == want && cur0 == want) { if (tries == 0) Log(L"cvars readback: r.RenderTargetPoolMin = %d (applied)", want); tries = 3; return; }
    tries++;
    if (cur1 < 0 || cur1 > 65536) { Log(L"rt pool: unexpected value %d at the cached cvar, left alone", cur1); tries = 3; return; }
    d[0] = want; d[1] = want;
    Log(L"rt pool: r.RenderTargetPoolMin was %d MB, set to %d MB (unused render targets kept up to that size)", cur1, want);
}


// ---------------------------------------------------------------------------------------
// 1.0.2: every cvar we use, mapped to its storage in build 27271468 (from the registration code:
// FAutoConsoleVariableRef -> the referenced static; TAutoConsoleVariable -> the object, whose +0x10
// is the TConsoleVariableData<T>* with the game-thread and render-thread values).
// kind: 0 ref int, 1 ref float, 2 ref bool (1 byte), 3 auto int, 4 auto float
// Without Ultra+ the same runtime set it would get from our bridge is written here, ~20 s after
// start like Ultra+ does (that set is proven at runtime on the reference PC), then kept every 10 s.
// ---------------------------------------------------------------------------------------
struct AllCVar { const char* name; uint32_t rva; int kind; };
static const AllCVar kAll[] = {
    { "D3D12.AdjustTexturePoolSizeBasedOnBudget", 0xae41344, 0 },
    { "D3D12.ResidencyManagement", 0xae40a20, 3 },
    { "RHI.TransientAllocator.BufferCacheSize", 0xaa0fca8, 0 },
    { "RHI.TransientAllocator.GarbageCollectLatency", 0xaa0fcb0, 0 },
    { "RHI.TransientAllocator.TextureCacheSize", 0xaa0fcac, 0 },
    { "d3d12.PoolAllocator.RTUAVTextureMaxAllocationSize", 0xae409ec, 0 },
    { "d3d12.PoolAllocator.RTUAVTextureVRAMPoolSize", 0xae409e8, 0 },
    { "d3d12.PoolAllocator.ReadOnlyTextureVRAMPoolSize", 0xaa18c30, 0 },
    { "gc.AllowIncrementalGather", 0xad39e20, 0 },
    { "gc.AllowIncrementalReachability", 0xad39e1c, 0 },
    { "gc.AllowParallelGC", 0xa9ddfb8, 0 },
    { "gc.FlushStreamingOnGC", 0xad39d04, 0 },
    { "gc.IncrementalBeginDestroyEnabled", 0xa9ddfdc, 0 },
    { "gc.IncrementalGCTimePerFrame", 0xaaa0124, 1 },
    { "gc.IncrementalReachabilityTimeLimit", 0xa9ddfe4, 1 },
    { "gc.TimeBetweenPurgingPendingKillObjects", 0xaaa0110, 1 },
    { "r.DefaultFeature.MotionBlur", 0xaebb140, 3 },
    { "r.FilmGrain", 0xae100e8, 3 },
    { "r.GPUCrashDebugging", 0xae4e3a8, 3 },
    { "r.GPUCrashDebugging.Aftermath", 0xad71bb0, 3 },
    { "r.GPUCrashDebugging.Aftermath.Callstack", 0xad71be0, 3 },
    { "r.GPUCrashDebugging.Aftermath.Markers", 0xad71bc8, 3 },
    { "r.GPUCrashDebugging.Aftermath.ResourceTracking", 0xad71bf8, 3 },
    { "r.GPUCrashDebugging.Aftermath.ShaderRegistration", 0xad71c40, 3 },
    { "r.GPUCrashDebugging.Aftermath.TrackAll", 0xad71c28, 3 },
    { "r.GPUCrashDebugging.Breadcrumbs", 0xae4e3c0, 3 },
    { "r.LumenScene.SurfaceCache.CardCapturesPerFrame", 0xaa12d30, 0 },
    { "r.MaxAnisotropy", 0xac2ffb8, 3 },
    { "r.MotionBlur.Max", 0xaebb1d0, 4 },
    { "r.MotionBlurQuality", 0xac2fd48, 3 },
    { "r.Nanite.Streaming.MaxPageInstallsPerFrame", 0xaa96bd0, 0 },
    { "r.Nanite.Streaming.MaxPendingPages", 0xaa96bc8, 0 },
    { "r.Nanite.Streaming.NumInitialRootPages", 0xaa96bbc, 0 },
    { "r.Nanite.Streaming.StreamingPoolSize", 0xaa96bb8, 0 },
    { "r.RDG.TransientAllocator", 0xaa24380, 0 },
    { "r.RDG.TransientExtractedResources", 0xaa24388, 0 },
    { "r.RenderTargetPoolMin", 0xac2ff58, 3 },
    { "r.SceneCapture.CubeSinglePass", 0xaa16095, 2 },
    { "r.SceneColorFringe.Max", 0xaebb200, 4 },
    { "r.SceneColorFringeQuality", 0xac2fce8, 3 },
    { "r.SceneRenderTargetResizeMethod", 0xae10910, 3 },
    { "r.Shadow.MaxNumPointShadowCacheUpdatesPerFrame", 0xaa16bc8, 0 },
    { "r.Shadow.MaxNumSpotShadowCacheUpdatesPerFrame", 0xaa16bcc, 0 },
    { "r.Shadow.Virtual.MaxPhysicalPages", 0xae2e1c8, 3 },
    { "r.SkyLight.RealTimeReflectionCapture.TimeSlice", 0xae085f0, 3 },
    { "r.SkyLight.RealTimeReflectionCapture.TimeSlice.SkyCloudCubeFacePerFrame", 0xae08608, 3 },
    { "r.Streaming.AllowParallelStreamingRenderAssets", 0xaec2518, 0 },
    { "r.Streaming.AmortizeCPUToGPUCopy", 0xaec2950, 3 },
    { "r.Streaming.DropMips", 0xaec32e0, 3 },
    { "r.Streaming.FramesForFullUpdate", 0xaec34a8, 3 },
    { "r.Streaming.HiddenPrimitiveScale", 0xaec3340, 4 },
    { "r.Streaming.LimitPoolSizeToVRAM", 0xaec33d0, 3 },
    { "r.Streaming.MaxNumTexturesToStreamPerFrame", 0xaec2968, 3 },
    { "r.Streaming.MaxTempMemoryAllowed", 0xaec32c8, 3 },
    { "r.Streaming.OverlapAssetAndLevelTicks", 0xaec2888, 3 },
    { "r.Streaming.PoolSize", 0xaec3280, 3 },
    { "r.Streaming.UseBackgroundThreadPool", 0xaec2980, 3 },
    { "r.StaticMeshLODDistanceScale", 0xae115a8, 4 },
    { "r.ViewDistanceScale", 0xac300c0, 4 },
    { "grass.CullDistanceScale", 0xaa26b00, 1 },
    { "foliage.DitheredLOD", 0xae9fa18, 3 },
    { "r.Streaming.UseFixedPoolSize", 0xaec3268, 3 },
    { "r.VT.MaxUploadsPerFrame", 0xaec7050, 3 },
    { "r.pso.EnableAsyncCacheConsolidation", 0xaa22628, 2 },
    { "r.pso.evictiontime", 0xae4d840, 3 },
    { "s.AsyncLoadingTimeLimit", 0xaa6b71c, 1 },
    { "s.AsyncLoadingUseFullTimeLimit", 0xae97774, 0 },
    { "s.ContinuouslyIncrementalGCWhileLevelsPendingPurge", 0xaa6b744, 0 },
    { "s.ForceGCAfterLevelStreamedOut", 0xaa6b740, 0 },
    { "s.IoDispatcherBufferMemoryMB", 0xa9d2044, 0 },
    { "s.IoDispatcherDecompressionWorkerCount", 0xa9d2048, 0 },
    { "s.LevelStreamingActorsUpdateTimeLimit", 0xaa6b724, 1 },
    { "s.LevelStreamingAddPrimitiveGranularity", 0xaa6b730, 0 },
    { "s.LevelStreamingComponentsRegistrationGranularity", 0xaa6b72c, 0 },
    { "s.LevelStreamingComponentsUnregistrationGranularity", 0xaa6b734, 0 },
    { "s.LevelStreamingRouteActorEndPlayForRemoveFromWorldGranularity", 0xae97778, 0 },
    { "s.PriorityAsyncLoadingExtraTime", 0xaa6b720, 1 },
    { "s.PriorityLevelStreamingActorsUpdateExtraTime", 0xaa6b728, 1 },
    { "s.UnregisterComponentsTimeLimit", 0xaa6b73c, 1 },
    { "s.UseBackgroundLevelStreaming", 0xaa6b718, 0 },
    { "t.IdleWhenNotForeground", 0xac2ff70, 3 },
    { "t.MaxFPS", 0xaeca628, 4 },
    { "wp.Runtime.HLOD.WarmupEnabled", 0xaec8f40, 3 },
    { "wp.Runtime.HLOD.WarmupNanite", 0xaec8f70, 3 },
    { "wp.Runtime.HLOD.WarmupNumFrames", 0xaec8f88, 3 },
    { "wp.Runtime.HLOD.WarmupVT", 0xaec8f58, 3 },
};
static bool ForUltraPlus(const std::string& k);
static bool InKnownTable(const char* n);
static bool DirectRuntimeName(const char* n) {
    std::string k = n;
    if (InKnownTable(n)) return false;
    if (g_renderAdaptOn && !strcmp(n, "r.Shadow.MaxNumSpotShadowCacheUpdatesPerFrame")) return false;                                     // handled by the 1.9 table / adaptive / GC hold
    if (!k.compare(0, 12, "r.MotionBlur") || !k.compare(0, 27, "r.DefaultFeature.MotionBlur")) return true;
    return ForUltraPlus(k);
}
static void* CVarSlot(const AllCVar& c, int& kind) {
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    kind = c.kind;
    if (c.kind <= 2) return At(c.rva);
    void* data = *(void**)(At(c.rva) + 0x10);
    if (!data || *(void**)(At(c.rva) + 8) == nullptr) return nullptr;    // not constructed yet
    return data;
}
// +1: higher is better quality (only raised), -1: lower is better (only lowered), 0: plain value
static int QualityDirection(const char* n) {
    static const char* up[] = { "r.Shadow.Virtual.MaxPhysicalPages", "r.Nanite.Streaming.StreamingPoolSize",
        "r.Streaming.PoolSize", "r.ViewDistanceScale", "grass.CullDistanceScale", "r.MaxAnisotropy" };
    for (auto u : up) if (!strcmp(n, u)) return 1;
    if (!strcmp(n, "r.StaticMeshLODDistanceScale")) return -1;
    return 0;
}
static int g_directApplied, g_directFixed;
static void ApplyDirectRuntime(bool first) {
    if (!g_cfg.DirectRuntime || g_ultraPlus || !KnownBuild()) return;
    static bool disabled = false, marked = false;
    if (first) {
        std::wstring dis = PathJoin(g_dir, L"VMTraversalFix.direct.disabled");
        if (GetFileAttributesW(dis.c_str()) != INVALID_FILE_ATTRIBUTES) { disabled = true; Log(L"direct: runtime cvars off (VMTraversalFix.direct.disabled exists)"); }
    }
    if (disabled) return;
    if (!marked) { marked = true; HANDLE h = CreateFileW(PathJoin(g_dir, L"VMTraversalFix.direct").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr); if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    static uint8_t count[sizeof(kAll) / sizeof(kAll[0])];
    int applied = 0, fixed = 0, pending = 0;
    for (size_t i = 0; i < sizeof(kAll) / sizeof(kAll[0]); i++) {
        auto& c = kAll[i];
        std::string v;
        if (!DirectRuntimeName(c.name) || !OurValue(c.name, v)) continue;
        int kind; void* p = CVarSlot(c, kind);
        if (!p) { pending++; continue; }
        if (kind == 2) {
            uint8_t want = atoi(v.c_str()) ? 1 : 0;
            if (*(volatile uint8_t*)p == want) { applied++; continue; }
            if (count[i] >= 5) continue;
            count[i]++; *(volatile uint8_t*)p = want; fixed++;
        } else {
            bool isF = kind == 1 || kind == 4;
            uint32_t want; if (isF) { float f = (float)atof(v.c_str()); memcpy(&want, &f, 4); } else want = (uint32_t)atol(v.c_str());
            volatile uint32_t* q = (volatile uint32_t*)p;
            bool same = q[0] == want && (kind <= 2 || q[1] == want);
            if (same) { applied++; continue; }
            // 1.1.3: quality budgets never go below what the game's own settings chose (e.g. a
            // scalability level with more virtual shadow map pages than ours keeps its value)
            int dir = QualityDirection(c.name);
            if (dir) {
                uint32_t cur = q[0];
                double cv = isF ? (double)*(volatile float*)q : (double)(int32_t)cur;
                double wv = isF ? atof(v.c_str()) : (double)(int32_t)want;
                if ((dir > 0 && cv >= wv) || (dir < 0 && cv <= wv)) {
                    if (!(count[i] & 0x80)) { count[i] |= 0x80; Log(L"direct: %hs kept at the game's %g (better than our %hs)", c.name, cv, v.c_str()); }
                    applied++; continue;
                }
            }
            if ((count[i] & 0x7F) >= 5) continue;
            if (!(count[i] & 0x7F)) {
                if (isF) Log(L"direct: %hs %g -> %hs", c.name, (double)*(volatile float*)q, v.c_str());
                else Log(L"direct: %hs %d -> %hs", c.name, (int)(int32_t)q[0], v.c_str());
            }
            count[i]++; q[0] = want; if (kind >= 3) q[1] = want; fixed++;
            if ((count[i] & 0x7F) == 5) Log(L"direct: %hs keeps being changed by the game, left to it", c.name);
        }
    }
    g_directApplied = applied; g_directFixed += fixed;
    if (first || fixed) Log(L"direct: %d runtime cvars written (no Ultra+), %d already set, %d not ready", fixed, applied, pending);
}

static void CheckCVars(bool firstPass) {
    ApplyRTPoolMin();
    static bool known = KnownBuild();
    if (!known) { if (firstPass) Log(L"cvars readback: unknown exe build, skipped"); return; }
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    int ok = 0, fixed = 0, notTaken = 0;
    for (auto& k : kKnown) {
        std::string ours;
        if (!OurValue(k.name, ours)) continue;
        if (g_adaptiveOn && (k.rva == 0xaa6b71c || k.rva == 0xaa6b724)) continue;
        if (k.rva == 0xaaa0110 && g_gcHeld) continue;
        volatile uint32_t* p = (volatile uint32_t*)At(k.rva);
        uint32_t cur = *p, want;
        if (k.isFloat) { float f = (float)atof(ours.c_str()); memcpy(&want, &f, 4); }
        else want = (uint32_t)atol(ours.c_str());
        float cf; memcpy(&cf, &cur, 4);
        if (cur == want) { ok++; if (firstPass) Log(L"cvars readback: %hs = %hs (applied)", k.name, ours.c_str()); continue; }
        notTaken++;
        bool startupOnly = !strcmp(k.name, "s.IoDispatcherDecompressionWorkerCount") || !strcmp(k.name, "r.RDG.TransientAllocator") || !strcmp(k.name, "r.Nanite.Streaming.NumInitialRootPages");
        // Ultra+ can set these from its lighting/Nanite presets: leave them to it at runtime
        if (g_ultraPlus && (k.rva == 0xaa12d30 || k.rva == 0xaa96bd0)) startupOnly = true;
        if (g_renderAdaptOn && (k.rva == 0xaa12d30 || k.rva == 0xaa96bd0 || k.rva == 0xaa16bc8)) continue;
        if (k.isFloat) Log(L"cvars readback: %hs is %g, wanted %hs%ls", k.name, cf, ours.c_str(), cur == k.defBits ? L" (engine default: the command line did not take)" : L" (changed by the game)");
        else Log(L"cvars readback: %hs is %d, wanted %hs%ls", k.name, (int)cur, ours.c_str(), cur == k.defBits ? L" (engine default: the command line did not take)" : L" (changed by the game)");
        static int reapplied[16];
        int idx = (int)(&k - kKnown);
        if (g_cfg.DirectApply && !startupOnly && reapplied[idx] < 3) {
            reapplied[idx]++;
            InterlockedExchange((volatile LONG*)p, (LONG)want);
            fixed++;
            Log(L"cvars direct: %hs set to %hs in the engine", k.name, ours.c_str());
        }
    }
    if (firstPass || fixed) Log(L"cvars readback: %d applied, %d not, %d written directly", ok, notTaken, fixed);
}


// ---------------------------------------------------------------------------------------
// 1.10: frame timing on the GameThread (PeekMessageW is pumped once per frame) and an
// adaptive level-streaming budget written into the engine statics of this build.
// ---------------------------------------------------------------------------------------
typedef BOOL(WINAPI* PeekMessageW_t)(LPMSG, HWND, UINT, UINT, UINT);
static PeekMessageW_t oPeekMessageW;
static double g_lastPeek, g_frameStart, g_ema = 16.0, g_hitchUntil, g_loadingUntilSmooth;
static bool g_loading;
static float g_curBudget = -1;
static volatile LONG64 g_frames, g_frameSumUs;
static volatile LONG g_hist[1001];          // 0.25 ms buckets up to 250 ms
static volatile LONG g_hitchCount; static volatile LONG g_worstUs;
struct HitchRec { double at; float ms; float budget; };
static HitchRec g_hitchRing[64]; static volatile LONG g_hitchW, g_hitchR;

static void SetBudget(float ms) {
    if (ms == g_curBudget) return;
    g_curBudget = ms;
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    // s.AsyncLoadingTimeLimit and s.LevelStreamingActorsUpdateTimeLimit (plain floats)
    *(volatile float*)At(0xaa6b71c) = ms;
    // actor registration stays short while playing (the game's own value is 1.0 ms); loading gets it all
    float actors = ms >= 10.0f ? ms : (ms / 3.0f < 0.5f ? 0.5f : (ms / 3.0f > 1.0f ? 1.0f : ms / 3.0f));
    *(volatile float*)At(0xaa6b724) = actors;
}

// 1.15 (idea from OblivionPerfFix GcPassAfterBusy): the timed GC pass fires when its timer runs
// out, even in the frame right after a hitch, stacking two spikes. After a hitch the interval is
// raised for 0.5 s (never more than 2 s in a row), so the pass runs on the first calm frame.
static double g_gcHoldUntil, g_gcHoldStart; static uint32_t g_gcBase; static LONG g_gcHolds;
static void GcHold(double t, bool hitch) {
    static bool known = KnownBuild();
    if (!g_cfg.GcAfterBusy || !known) return;
    volatile uint32_t* p = (volatile uint32_t*)(At(0xaaa0110));
    if (hitch && !g_loading) {
        if (!g_gcHeld) {
            g_gcBase = *p; g_gcHoldStart = t;
            float big = 1.0e6f; uint32_t b; memcpy(&b, &big, 4);
            g_gcHeld = true; *p = b; g_gcHolds++;
        }
        if (t - g_gcHoldStart < 1.5) g_gcHoldUntil = t + 0.5;
    } else if (g_gcHeld && t >= g_gcHoldUntil) {
        *p = g_gcBase; g_gcHeld = false;
    }
}

// 1.0.3: shadow-cache updates, Lumen card captures and Nanite page installs at the game's own
// values while frames are calm; the limited values (2/2, 150, 64) only while loading and for 1 s
// after a hitch or a frame over 1.6x the average. Plain statics of build 27271468.
static void RenderAdapt(double t, bool hitch, double dt) {
    if (!g_renderAdaptOn) return;
    static double limitUntil = 1e30; static int state = -1;   // limited until the first calm second
    if (g_loading || hitch || dt > 1.6 * g_ema + 2.0) limitUntil = t + 1.0;
    else if (limitUntil > 1e29) limitUntil = t + 1.0;
    int want = t < limitUntil ? 0 : 1;
    if (want == state) return;
    state = want;
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    bool full = want || !g_cfg.AdaptiveShadows;
    *(volatile int32_t*)At(0xaa16bc8) = full ? -1 : 2;     // point light shadow cache updates
    *(volatile int32_t*)At(0xaa16bcc) = full ? -1 : 2;     // spot light shadow cache updates
    if (!g_ultraPlus) {
        *(volatile int32_t*)At(0xaa12d30) = want ? 300 : 150; // Lumen card captures
        *(volatile int32_t*)At(0xaa96bd0) = full ? 128 : 64;  // Nanite page installs
    }
    if (want) g_renderFull++; else g_renderLimited++;
}

static void OnFrame(double t) {
    if (g_frameStart == 0) { g_frameStart = t; return; }
    double dt = (t - g_frameStart) * 1000.0;
    g_frameStart = t;
    if (dt <= 0) return;
    g_frames++; g_frameSumUs += (LONG64)(dt * 1000);
    int b = (int)(dt * 4); if (b > 1000) b = 1000; g_hist[b]++;
    if (g_cfg.Profiler && dt >= g_cfg.ProfilerMinMs) { g_profReqAt = t; g_profReqMs = dt; InterlockedIncrement(&g_profReqSeq); }
    if (dt > g_cfg.HitchMs) {
        g_hitchCount++;
        if (dt * 1000 > g_worstUs) g_worstUs = (LONG)(dt * 1000);
        LONG w = g_hitchW;
        if (w - g_hitchR < 64) { g_hitchRing[w & 63] = { t, (float)dt, g_curBudget }; g_hitchW = w + 1; }
    }
    if (!g_adaptiveOn) return;
    float minMs = g_cfg.AdaptiveMinMs10 / 10.0f, maxMs = g_cfg.AdaptiveMaxMs10 / 10.0f;
    if (dt > 250) { if (g_gcHeld) { *(volatile uint32_t*)(At(0xaaa0110)) = g_gcBase; g_gcHeld = false; }
        g_loading = true; g_loadingUntilSmooth = t + 2.0; SetBudget((float)g_cfg.AdaptiveLoadingMs); return; }
    if (g_loading) {
        if (dt > 40) g_loadingUntilSmooth = t + 2.0;
        if (t < g_loadingUntilSmooth) return;
        g_loading = false;
    }
    bool hitch = dt > 2.5 * g_ema && dt > 20;
    if (!hitch) g_ema = g_ema * 0.95 + dt * 0.05;
    if (hitch) g_hitchUntil = t + 1.0;
    GcHold(t, hitch);
    RenderAdapt(t, hitch, dt);
    float want = t < g_hitchUntil ? minMs : (float)(g_ema * g_cfg.AdaptiveSharePct / 100.0);
    if (want < minMs) want = minMs; if (want > maxMs) want = maxMs;
    want = (float)((int)(want * 4 + 0.5)) / 4.0f;   // 0.25 ms steps: fewer writes
    SetBudget(want);
}

static BOOL WINAPI hkPeekMessageW(LPMSG m, HWND h, UINT a, UINT b, UINT r) {
    if (GetCurrentThreadId() == g_mainTid) {
        double t = Now();
        if (t - g_lastPeek > 0.0007) {
            OnFrame(t);
        }
        g_lastPeek = t;
    }
    return oPeekMessageW(m, h, a, b, r);
}

static void InstallFrameTiming() {
    g_adaptiveOn = g_cfg.AdaptiveStreaming && g_cfg.DirectApply && KnownBuild();
    g_renderAdaptOn = g_cfg.AdaptiveRender && g_cfg.RenderSpikes && KnownBuild();
    int n = PatchIAT(GetModuleHandleW(nullptr), "PeekMessageW", (void*)hkPeekMessageW, (void**)&oPeekMessageW);
    if (!oPeekMessageW) { Log(L"frames: PeekMessageW not hooked, frame timing off"); g_adaptiveOn = false; return; }
    Log(L"frames: GameThread frame timing on (%d hook); adaptive streaming budget %ls (%d%% of the frame, %.1f..%.1f ms, %d ms while loading)",
        n, g_adaptiveOn ? L"on" : L"off", g_cfg.AdaptiveSharePct, g_cfg.AdaptiveMinMs10 / 10.0, g_cfg.AdaptiveMaxMs10 / 10.0, g_cfg.AdaptiveLoadingMs);
}

static void ReportFrames(bool summary) {
    while (g_hitchR < g_hitchW) {
        HitchRec h = g_hitchRing[g_hitchR & 63]; g_hitchR++;
        static int lines = 0;
        if (++lines <= 300) Log(L"hitch: %.1f ms at %.1f s (loading budget %.2f ms)", h.ms, h.at, h.budget);
    }
    if (!summary || g_frames < 10) return;
    LONG64 n = 0; for (int i = 0; i <= 1000; i++) n += g_hist[i];
    LONG64 acc = 0; double p99 = 0, p999 = 0;
    for (int i = 1000; i >= 0; i--) { acc += g_hist[i]; if (!p999 && acc * 1000 >= n) p999 = i / 4.0; if (!p99 && acc * 100 >= n) { p99 = i / 4.0; break; } }
    double avg = g_frameSumUs / 1000.0 / g_frames;
    if (KnownBuild()) {
        uint32_t kb = *(volatile uint32_t*)(At(0xAA248D0) + 0x48);
        DEVMODEW dm{}; dm.dmSize = sizeof dm;
        int hz = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) ? (int)dm.dmDisplayFrequency : 0;
        Log(L"gpu pools: render target pool %u MB in use+unused; monitor %d Hz", kb / 1024, hz);
    }
    Log(L"frames: %lld game frames, avg %.2f ms (%.0f fps real), 1%% low %.1f ms, 0.1%% low %.1f ms, hitches >%d ms %ld (worst %.1f ms), loading budget now %.2f ms, GC held after hitch %ld times, render full/limited switches %ld/%ld",
        g_frames, avg, 1000.0 / avg, p99, p999, g_cfg.HitchMs, g_hitchCount, g_worstUs / 1000.0, g_curBudget, g_gcHolds, g_renderFull, g_renderLimited);
}


// ---------------------------------------------------------------------------------------
// 1.13: hitch profiler. Every ~1 ms the GameThread and the RenderThread are suspended for a few
// microseconds: RIP and the return addresses found on the top 6 KB of the stack (values that
// point just after a call instruction in the exe) are kept in a ring. When a frame took longer
// than ProfilerMinMs, the samples of that frame are summed and the top exe addresses are logged
// (exe+RVA, resolved offline). Nothing is allocated or locked while a thread is suspended.
// ---------------------------------------------------------------------------------------
struct ProfSample { double t; uint8_t th; uint8_t n; uint32_t rip; uint32_t ret[30]; };
static const int kProfRing = 8192;
static ProfSample* g_prof;
static LONG g_profW;
static uint8_t* g_exeBase; static uint32_t g_textLo, g_textHi;

static bool IsCallSite(uint32_t rva) {
    if (rva < g_textLo + 8 || rva >= g_textHi) return false;
    const uint8_t* p = g_exeBase + rva;
    if (p[-5] == 0xE8) return true;                                   // call rel32
    if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) return true;          // call [rip+disp32] / [reg+disp32]
    if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) return true;          // call [reg+disp8]
    if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) return true;          // call reg / [reg]
    if (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10) return true;          // call [reg+reg*s+disp32]
    return false;
}

static void ProfSampleThread(HANDLE th, uint8_t idx, uint8_t* stackCopy) {
    CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
    if (SuspendThread(th) == (DWORD)-1) return;
    bool ok = GetThreadContext(th, &c) != 0;
    SIZE_T got = 0;
    if (ok) {
        MEMORY_BASIC_INFORMATION mbi;
        SIZE_T want = 6144;
        if (VirtualQuery((void*)c.Rsp, &mbi, sizeof mbi)) {
            SIZE_T left = (uint8_t*)mbi.BaseAddress + mbi.RegionSize - (uint8_t*)c.Rsp;
            if (want > left) want = left;
            memcpy(stackCopy, (void*)c.Rsp, want); got = want;
        }
    }
    ResumeThread(th);
    if (!ok) return;
    ProfSample& s = g_prof[g_profW & (kProfRing - 1)];
    s.t = Now(); s.th = idx; s.n = 0;
    uint64_t rip = c.Rip - (uint64_t)g_exeBase;
    s.rip = rip < g_textHi ? (uint32_t)rip : 0;
    for (SIZE_T o = 0; o + 8 <= got && s.n < 30; o += 8) {
        uint64_t v = *(uint64_t*)(stackCopy + o) - (uint64_t)g_exeBase;
        if (v < g_textHi && IsCallSite((uint32_t)v)) {
            bool dup = false;
            for (int i = 0; i < s.n; i++) if (s.ret[i] == (uint32_t)v) { dup = true; break; }
            if (!dup) s.ret[s.n++] = (uint32_t)v;
        }
    }
    g_profW++;
}

static void ProfReport(double at, double ms, int reportNo) {
    double from = at - ms / 1000.0 - 0.002;
    for (int th = 0; th < 2; th++) {
        std::unordered_map<uint32_t, int> incl, self;
        int total = 0;
        for (LONG i = g_profW - 1; i >= 0 && i >= g_profW - kProfRing; i--) {
            ProfSample& s = g_prof[i & (kProfRing - 1)];
            if (s.t > at) continue;
            if (s.t < from) break;
            if (s.th != th) continue;
            total++;
            if (s.rip) self[s.rip & ~0xFu]++;
            for (int k = 0; k < s.n; k++) incl[s.ret[k]]++;
        }
        if (!total) continue;
        std::vector<std::pair<int, uint32_t>> v;
        for (auto& e : incl) if (e.second * 5 >= total) v.push_back({ e.second, e.first });
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
        std::wstring line;
        wchar_t buf[48];
        for (size_t i = 0; i < v.size() && i < 40; i++) { swprintf(buf, 48, L" %X:%d", v[i].second, v[i].first); line += buf; }
        std::vector<std::pair<int, uint32_t>> r;
        for (auto& e : self) r.push_back({ e.second, e.first });
        std::sort(r.begin(), r.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::wstring hot;
        for (size_t i = 0; i < r.size() && i < 8; i++) { swprintf(buf, 48, L" %X:%d", r[i].second, r[i].first); hot += buf; }
        Log(L"profile #%d %ls, frame %.1f ms at %.1f s, %d samples | callers (rva:samples)%ls | hot rip%ls",
            reportNo, th == 0 ? L"GameThread" : L"RenderThread", ms, at, total, line.c_str(), hot.c_str());
    }
}

static DWORD WINAPI ProfilerThread(void*) {
    { typedef HRESULT(WINAPI* STD_t)(HANDLE, PCWSTR); auto f = (STD_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"); if (f) f(GetCurrentThread(), L"VMTraversalFix profiler"); }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    g_exeBase = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(g_exeBase + ((IMAGE_DOS_HEADER*)g_exeBase)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (!memcmp(sec[i].Name, ".text", 5)) { g_textLo = sec[i].VirtualAddress; g_textHi = sec[i].VirtualAddress + sec[i].Misc.VirtualSize; }
    if (!g_textHi) return 0;
    g_prof = (ProfSample*)VirtualAlloc(nullptr, sizeof(ProfSample) * kProfRing, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    uint8_t* stackCopy = (uint8_t*)VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_prof || !stackCopy) return 0;
    HANDLE gt = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, g_mainTid);
    HANDLE rt = nullptr;
    typedef HRESULT(WINAPI* GTD_t)(HANDLE, PWSTR*);
    auto gtd = (GTD_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
    LONG seenSeq = g_profReqSeq; int reports = 0; double lastFind = 0;
    Log(L"profiler: on (GameThread %lu; hitches >= %d ms are profiled, at most %d reports)", g_mainTid, g_cfg.ProfilerMinMs, g_cfg.ProfilerMaxReports);
    for (;;) {
        double t = Now();
        if (!rt && gtd && t - lastFind > 3) {
            lastFind = t;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            THREADENTRY32 te{ sizeof te };
            for (BOOL ok = Thread32First(snap, &te); ok && !rt; ok = Thread32Next(snap, &te)) {
                if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
                HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (!h) continue;
                PWSTR name = nullptr;
                if (SUCCEEDED(gtd(h, &name)) && name) {
                    if (!wcsncmp(name, L"RenderThread", 12)) { rt = h; Log(L"profiler: RenderThread %lu found", te.th32ThreadID); }
                    LocalFree(name);
                }
                if (rt != h) CloseHandle(h);
            }
            CloseHandle(snap);
        }
        if (gt) ProfSampleThread(gt, 0, stackCopy);
        if (rt) ProfSampleThread(rt, 1, stackCopy);
        LONG seq = g_profReqSeq;
        if (seq != seenSeq) {
            seenSeq = seq;
            double at = g_profReqAt, ms = g_profReqMs;
            if (reports < g_cfg.ProfilerMaxReports && Now() - at < 0.5) ProfReport(at, ms > 8000 ? 8000 : ms, ++reports);
        }
        Sleep(1);
    }
}

static std::wstring GuardPath() { return PathJoin(g_dir, L"VMTraversalFix.guard"); }

// CrashGuard (Hellraiser fix idea): a counter file is bumped at start and removed after 90 s.
static void CheckCrashGuard() {
    if (!g_cfg.CrashGuard) return;
    std::wstring gp = GuardPath();
    int count = 0;
    HANDLE h = CreateFileW(gp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        char b[16] = {}; DWORD r = 0; ReadFile(h, b, 15, &r, nullptr); CloseHandle(h);
        count = atoi(b);
    }
    g_prevEarlyExit = count >= 1;
    if (count >= 2) {
        g_safeMode = true;
        Log(L"crash guard: the game closed in the first 90 s %d times in a row -> SAFE MODE this session (only the menu crash fix). Delete VMTraversalFix.guard to leave it.", count);
    }
    h = CreateFileW(gp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        char b[16]; int n = snprintf(b, sizeof b, "%d", count + 1);
        DWORD w; WriteFile(h, b, n, &w, nullptr); CloseHandle(h);
    }
}

static DWORD WINAPI TweakThread(void*) {
    { typedef HRESULT(WINAPI* STD_t)(HANDLE, PCWSTR); auto f = (STD_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"); if (f) f(GetCurrentThread(), L"VMTraversalFix tweaks"); }
    double start = Now(), lastFreeLog = start;
    bool guardCleared = false;
    int total = 0;
    for (int i = 0;; i++) {
        Sleep(5000);
        double t = Now() - start;
        if (g_cfg.ThreadPriority && !g_safeMode && t < 180) {
            int n = RaiseEngineThreads();
            if (n) { total += n; Log(L"threads: %d engine thread(s) raised to above normal (total %d)", n, total); }
        }
        ReportFrames(i % 12 == 11);
        if (!g_safeMode && g_cfg.WriteCVars && (i == 2 || (i > 2 && i % 6 == 2))) CheckCVars(i == 2);
        if (!g_safeMode && g_cfg.WriteCVars && i >= 3 && (i - 3) % 2 == 0) ApplyDirectRuntime(i == 3);
        if (!guardCleared && t >= 90) {
            guardCleared = true;
            DeleteFileW(PathJoin(g_dir, L"VMTraversalFix.engineini").c_str());
            DeleteFileW(PathJoin(g_dir, L"VMTraversalFix.direct").c_str());
            if (g_cfg.CrashGuard) { DeleteFileW(GuardPath().c_str()); Log(L"crash guard: 90 s without closing, counter cleared"); }
        }
        if (g_cfg.FreeAsync && oVirtualFree && Now() - lastFreeLog >= 60) {
            lastFreeLog = Now();
            Log(L"free async: %lld blocks (%.0f MB) released off the game threads so far", g_freeCount, g_freeBytes / 1048576.0);
        }
    }
}

// ---------------------------------------------------------------------------------------
// Entry
// ---------------------------------------------------------------------------------------

static void Init() {
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_qpc0);
    InitializeCriticalSection(&g_logLock);
    GetModuleFileNameW(g_self, g_dir, MAX_PATH);
    if (wchar_t* s = wcsrchr(g_dir, L'\\')) *s = 0;
    // ...\ValorMortis\Binaries\Win64 -> ...\ValorMortis
    wcscpy_s(g_gameRoot, g_dir);
    for (int i = 0; i < 2; i++) if (wchar_t* s = wcsrchr(g_gameRoot, L'\\')) *s = 0;

    std::wstring lp = PathJoin(g_dir, L"VMTraversalFix.log");
    g_log = _wfopen(lp.c_str(), L"w");
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    Log(L"VMTraversalFix %ls loaded into %ls%ls", kVersion, exe, IsWine() ? L" (Wine/Proton)" : L"");
    const wchar_t* exeName = wcsrchr(exe, L'\\'); exeName = exeName ? exeName + 1 : exe;
    if (_wcsicmp(exeName, L"ValorMortis-Win64-Shipping.exe") != 0) {
        Log(L"not the Valor Mortis game exe, staying idle");
        return;
    }
    LoadConfig();
    ResolveAuto();
    g_mainTid = GetCurrentThreadId();
    if (g_cfg.FixNullBlueprintCalls) InstallCrashFix();
    CheckCrashGuard();
    if (g_safeMode) {
        g_cfg.WriteCVars = 0; g_cfg.BlockBeforeMenu = 0; g_cfg.FreeAsync = 0; g_cfg.MinWorkingSetMB = 0;
        g_cfg.ThreadPriority = 0; g_cfg.FullWarm = 0;
    }
    ApplyFrametime();
    ApplyWorkingSet();
    if (g_cfg.FreeAsync) InstallFreeAsync();
    if (!g_safeMode) InstallFrameTiming();
    if (!g_safeMode && g_cfg.Profiler && oPeekMessageW) { HANDLE t = CreateThread(nullptr, 0, ProfilerThread, nullptr, 0, nullptr); if (t) CloseHandle(t); }
    {
        std::wstring up = PathJoin(g_dir, L"ue4ss\\Mods\\UltraPlusExtensions\\enabled.txt");
        if (GetFileAttributesW(up.c_str()) != INVALID_FILE_ATTRIBUTES && (g_ultraPlus = true))
            Log(L"ultra+: detected (UE4SS). Its runtime console settings win over ours for the same names; its native stutter fixes (render target pool, upload pools, display metrics, DF buffers, VT) complement ours. Our hooks don't overlap with its hooks.");
    }
    { HANDLE t = CreateThread(nullptr, 0, TweakThread, nullptr, 0, nullptr); if (t) CloseHandle(t); }
    ApplyCVars();
    if (!g_safeMode && g_cfg.WriteCVars) EarlyWriteCVars();
    if (!g_safeMode) PatchRDGBufferPool();
    if (!g_cmdAppendW.empty() || (g_cfg.Prewarm && g_cfg.BlockBeforeMenu)) {
        HMODULE exe = GetModuleHandleW(nullptr);
        int w = PatchIAT(exe, "GetCommandLineW", (void*)hkGetCommandLineW, (void**)&oGetCommandLineW);
        int a = PatchIAT(exe, "GetCommandLineA", (void*)hkGetCommandLineA, (void**)&oGetCommandLineA);
        if (!oGetCommandLineW) oGetCommandLineW = GetCommandLineW;
        if (!oGetCommandLineA) oGetCommandLineA = GetCommandLineA;
        Log(L"cvars: command line hooks GetCommandLineW %d, GetCommandLineA %d", w, a);
    }
    if (g_cfg.Prewarm || g_cfg.LearnTrails) {
        ScanPaks();
        if (g_paks.empty()) { Log(L"paks: none found under %ls\\Content\\Paks, warming off", g_gameRoot); return; }
        LoadTrails();
        if (!g_safeMode) AutoPrewarmProfile();
        g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        InstallHooks();
        if (!oCloseHandle) { g_cfg.LearnTrails = 0; }
        if (g_cfg.Prewarm) {
            g_preloadDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            HANDLE t = CreateThread(nullptr, 0, PreloadMaster, nullptr, 0, nullptr);
            if (t) CloseHandle(t);
            t = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
            if (t) CloseHandle(t);
        }
    }
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        Init();
    } else if (reason == DLL_PROCESS_DETACH) {
        g_stop = 1;
        if (g_cfg.CrashGuard && g_dir[0]) { DeleteFileW(GuardPath().c_str()); DeleteFileW(PathJoin(g_dir, L"VMTraversalFix.engineini").c_str()); DeleteFileW(PathJoin(g_dir, L"VMTraversalFix.direct").c_str()); }   // a normal exit is not a crash
        if (reserved == nullptr) SaveTrails();   // FreeLibrary path only; at process exit the 60 s autosave covers it
        Log(L"unloading");
    }
    return TRUE;
}
