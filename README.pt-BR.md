# Valor Mortis Traversal StutterFix

![Valor Mortis Traversal StutterFix](docs/cover.png)

[English](README.md) | **Português**

*Corrige os engasgos de travessia e ao girar a câmera, o crash ao iniciar de dezembro de 2026.*

**Download:** [última versão](../../releases/latest) (`VMTraversalFix-1.1.5.zip`). Versão atual: **1.1.5** (compatível com o patch de 18/12/2026; configurações automáticas para cada PC).

## Configuração recomendada para o jogo ficar liso
- **SCSKiller** para os **engasgos de shader** (cache de PSO / pré-compilação de shaders).
- **Valor Mortis Traversal StutterFix** (VMTraversalFix, este mod) para os **engasgos de travessia** (streaming, carregamento de áreas novas, girar a câmera).

Os dois foram feitos para funcionar juntos: o VMTraversalFix não mexe em D3D12, DXGI, Streamline nem PSOs, então nunca conflita com o SCSKiller. O Ultra+ é opcional; o mod funciona com ou sem ele.

## Nenhuma perda visual - só melhorias
O VMTraversalFix **não** reduz nenhuma configuração gráfica, resolução ou qualidade de textura. Com o jogo no Épico, a imagem continua Épico ou melhor:
- **Texturas mais nítidas em ângulo**: filtro anisotrópico x16.
- **Menos pop-in**: o LODBoost mantém os modelos no detalhe máximo por mais distância e mostra objetos e grama mais longe.
- **Imagem mais limpa**: sem motion blur, aberração cromática e granulado (dá para religar qualquer um em [Visual] se você gostar).
- Sombras, Lumen e Nanite ficam na qualidade do próprio jogo. Só a velocidade de atualização deles é espalhada durante carregamentos e por 1 segundo depois de um engasgo, o que quase não se nota e evita o engasgo.
- As correções de engasgo agem no carregamento e na memória (pré-carregamento, reaproveitamento de buffers da GPU, streaming em partes), não na qualidade da imagem.

## O que faz
- **Pré-carregamento automático**: lê os arquivos do jogo para a RAM antes do menu. Olha a sua RAM, o tipo de disco (SSD/HD) e a CPU e decide quanto carregar. Com 64 GB carrega tudo; com 16-32 GB só o que o jogo mais usa; em HD não segura o jogo.
- **Fim dos engasgos ao girar a câmera**: guarda buffers e texturas de render da GPU em vez de apagar e recriar.
- **Streaming mais suave**: divide o carregamento de áreas em vários frames e segura a coleta de lixo logo depois de um engasgo, para não empilhar dois picos.
- **Correção do crash ao iniciar** do patch de 10/12/2026 (Blueprint chamando uma função de New Game+ que não existe).
- **Menos pop-in** (opcional): `[Quality] LODBoost = auto (pela VRAM) | 0 jogo | 1 alto | 2 máximo`
- Filtro anisotrópico x16, sem motion blur, sem aberração cromática, sem granulado.
- **Proteção contra crash**: se o jogo fechar 2 vezes seguidas nos primeiros 90 s, o mod entra em modo seguro. Se o jogo atualizar, as correções ligadas à versão se desligam sozinhas e o resto continua funcionando.

## Tudo o que o mod faz (lista completa)
**Pré-carregamento / travessia [Prewarm]**
- Lê os arquivos .ucas/.pak do jogo para o cache do Windows antes do menu, com várias threads.
- Tira a leitura sem buffer dos paks, para o jogo realmente usar o cache pré-carregado.
- **Aprende trilhas**: anota o que o jogo lê enquanto você anda (VMTraversalFix.trails) e, ao entrar numa área, aquece os dados que vêm a seguir (previsão).
- O modo automático escolhe quanto pré-carregar, quantas threads usar e se segura o jogo alguns segundos antes do menu, pela RAM, SSD/HD e CPU.

**Streaming e carregamento [Adaptive] [Extra] [Quality]**
- O tempo de carregamento de áreas por frame segue a folga real do frame: pequeno enquanto você joga, grande em telas de carregamento e portas (carrega mais rápido).
- Logo depois de um engasgo, o carregamento cai ao mínimo por 1 s e a coleta de lixo agendada espera 0,5 s, para dois picos nunca se somarem.
- Atores que saem de uma célula são processados aos poucos, em vez de todos num frame.
- Mais threads descompactando o IoStore e buffer maior.
- Streaming de texturas em paralelo ao tick dos níveis; pools de texturas e Nanite dimensionados pela sua VRAM.
- Modelos de longe (HLOD) da próxima área aquecidos alguns frames antes de aparecer.

**Engasgos ao girar a câmera [RootFix] [Adaptive]**
- Buffers da GPU guardados por 900 frames em vez de 30 (o jogo apagava e recriava toda vez que você girava a câmera).
- Pool mínimo de render targets maior e render targets reaproveitados, para não recriar texturas no meio do frame.
- Pool do D3D12 RHI para texturas UAV/render target e cache maior de recursos transitórios (ajustes do próprio Unreal, sem hooks em D3D).

**Picos de GPU [Extra]**
- Captura do céu dividida em vários frames; cache de sombras, capturas Lumen e envio de páginas Nanite espalhados.
- **AdaptiveRender**: sombras, Lumen e Nanite na qualidade cheia do jogo enquanto o frame está folgado; os limites só entram em carregamentos e por 1 s depois de um engasgo.
- O cache de PSOs do Unreal não é esvaziado a cada 60 s (tira um pico periódico).
- NVIDIA Aftermath/breadcrumbs desligados (menos CPU, mesma imagem).

**Imagem [Visual] [CVars] [Quality]**
- Filtro anisotrópico x16.
- Motion blur, aberração cromática e granulado desligados (funciona sem o Ultra+).
- LODBoost: modelos no detalhe máximo por mais distância e objetos/grama aparecendo mais longe (menos pop-in).

**Frametime [Frametime]**
- Economia de energia do Windows desligada para o jogo, timer de 1 ms, prioridade acima do normal para o processo e para GameThread/RenderThread/RHIThread.
- Blocos grandes de memória liberados numa thread separada (técnica do fix do Jedi Fallen Order).
- RAM mínima reservada para o jogo (no máximo 25% da sua RAM).
- O jogo continua rodando liso quando perde o foco.

**Estabilidade [CrashFix] [Safety]**
- Corrige o crash do menu principal do patch de dezembro de 2026 (chamada nula de Blueprint).
- Proteção contra crash: duas saídas cedo seguidas colocam o mod em modo seguro (apague VMTraversalFix.guard para sair).
- Toda escrita na memória confere a build do jogo; em outra build essas partes se desligam e o log avisa.
- Com o Ultra+ instalado, os ajustes de runtime são entregues ao Ultra+ em vez de aplicados duas vezes.

**Diagnóstico [Profiler]**
- O VMTraversalFix.log mostra o que foi aplicado, fps médio, 1% / 0,1% low e engasgos. Profiler=1 também anota onde o jogo gastou o tempo nos engasgos grandes (desligado por padrão).

## Requisito
[Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases) (x64) de ThirteenAG. Baixe o **Ultimate-ASI-Loader_x64.zip** e renomeie o **dinput8.dll** para **winmm.dll**. Pule este passo se você já usa um ASI Loader neste jogo.

## Instalação - Windows
1. Abra a pasta do jogo:
`...\steamapps\common\Valor Mortis\ValorMortis\Binaries\Win64\`
(a pasta do ValorMortis-Win64-Shipping.exe)
2. Coloque o **winmm.dll** (ASI Loader) nela.
3. Extraia o **VMTraversalFix.asi** e o **VMTraversalFix.ini** nela.

A primeira abertura pode demorar alguns segundos a mais por causa do pré-carregamento.

## Instalação - Linux / Steam Deck (Proton)
1. Os mesmos arquivos e a mesma pasta do Windows.
2. Steam > Valor Mortis > Propriedades > Opções de inicialização:
`WINEDLLOVERRIDES="winmm=n,b" %command%`
3. Se o VMTraversalFix.log mostrar VRAM 0 MB, coloque a VRAM da sua placa no ini: `[CVars] VRAMMB=16384`

*O suporte a Linux/Proton ainda não foi testado. Relatos são bem-vindos.*

## Principais opções (VMTraversalFix.ini)
Tudo está comentado no ini. Apague o ini para voltar aos padrões.

```ini
[Prewarm]
Auto=1            ; 1 = decide o pré-carregamento pela sua RAM/SSD/CPU, 0 = usa os valores manuais

[Quality]
LODBoost=auto     ; auto (16 GB+ de VRAM -> 2, 10 GB+ -> 1) | 0 jogo | 1 alto | 2 máximo

[Visual]
NoMotionBlur=1
NoChromaticAberration=1
NoFilmGrain=1
```

## Compatibilidade
- Windows 10/11 64 bits, placas NVIDIA, AMD ou Intel.
- Funciona com o SCSKiller (recomendado) e com ou sem o Ultra+. Com o Ultra+ instalado, o mod entrega os ajustes de runtime ao Ultra+ para os dois não brigarem.
- As correções que escrevem na memória do jogo valem para duas builds: 27271468 (dezembro de 2026) e o patch de 18/12/2026. Em qualquer outra build elas se desligam sozinhas (o log avisa) e o resto continua funcionando.

## Desinstalar
Apague todos os arquivos VMTraversalFix.* (e o winmm.dll, se você colocou só para este mod).

## Compilar a partir do código
O mod é um único arquivo C++, sem dependências além do SDK do Windows.

**MinGW-w64 (Linux, WSL ou MSYS2)** (testado):
```sh
./build.sh          # -> build/VMTraversalFix.asi + VMTraversalFix.ini
```
(Debian/Ubuntu: `sudo apt install g++-mingw-w64-x86-64`.) Cada push também é compilado pelo GitHub Actions; o resultado fica anexado à execução do workflow.

**Visual Studio (prompt x64 Native Tools)** - ainda não testado:
```bat
cl /O2 /EHsc /std:c++17 /LD src\VMTraversalFix.cpp /Fe:VMTraversalFix.asi
```

## Estrutura do repositório
- `src/VMTraversalFix.cpp` - código-fonte completo do plugin ASI.
- `config/VMTraversalFix.ini` - configuração padrão (o mod também cria na primeira abertura).
- Nenhum arquivo do jogo nem binário de terceiros está incluído (baixe o ASI Loader na página dele).

## Licença
MIT, veja [LICENSE](LICENSE). Valor Mortis pertence aos seus desenvolvedores; este é um mod não oficial feito por fã.

## Créditos
- Ultimate ASI Loader de ThirteenAG (licença MIT), necessário, não incluído.
- Agradecimentos aos autores do SCSKiller e do Ultra+.
