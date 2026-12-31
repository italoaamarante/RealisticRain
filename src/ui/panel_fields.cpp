#include "ui/panel_fields.h"

#include <cmath>
#include <cstring>
#include <iterator>
#include <string>

#include "config/ini.h"
#include "ui/i18n.h"

namespace rr::ui {
namespace {

using C = Config;

// clang-format off
constexpr FloatField kFloats[] = {
    // CHUVA
    {"Rain", "Intensity", &C::intensity, 0.0f, 1.0f, 0.01f, "%.2f", "", "Intensidade", "Intensidade (reserva)",
     "Intensidade da chuva usada na fonte Manual. Na fonte Jogo, só entra em uso se o clima do jogo não puder ser lido. "
     "Referência: 0,1 garoa, 0,3 chuva fraca, 0,5 moderada, 0,75 forte e 1 tempestade.", false, kPageRain},
    {"Weather", "RainTransition", &C::rainTransition, 0.0f, 300.0f, 1.0f, "%.0f", "s", "Transição", nullptr,
     "Tempo, em segundos, que a chuva leva para aumentar ou diminuir no vidro quando a intensidade muda.", false, kPageRain},
    {"Advanced", "CoverSensitivity", &C::coverDepthThreshold, 0.0f, 1.0f, 0.01f, "%.2f", "", "Alcance", nullptr,
     "Altura máxima de uma estrutura acima do caminhão para ser considerada cobertura, de 4 m (0) a 16 m (1).", false, kPageRain},
    // GRÁFICOS (the old APARÊNCIA page)
    {"Visual", "Refraction", &C::refraction, 0.0f, 2.0f, 0.01f, "%.2f", "", "Refração", nullptr,
     "Intensidade do efeito de lente das gotas. O valor 1 reproduz a refração real da água.", false, kPageGraphics},
    {"Visual", "Distortion", &C::distortion, 0.0f, 2.0f, 0.01f, "%.2f", "", "Distorção", nullptr,
     "Quanto a película e os rastros de água deformam a imagem vista através do vidro.", false, kPageGraphics},
    {"Visual", "Reflection", &C::reflection, 0.0f, 2.0f, 0.01f, "%.2f", "", "Reflexo", nullptr,
     "Reflexo da cabine e do ambiente na superfície da água.", false, kPageGraphics},
    {"Visual", "Specular", &C::specular, 0.0f, 2.0f, 0.01f, "%.2f", "", "Brilho das luzes", nullptr,
     "Brilho de luzes fortes, como faróis e sol, visto através das gotas.", false, kPageGraphics},
    {"Visual", "LensBlur", &C::lensBlur, -3.0f, 2.0f, 0.01f, "%.2f", "", "Desfoque na gota", nullptr,
     "Nitidez da imagem vista através de cada gota. Valores negativos deixam a imagem mais nítida; positivos, mais borrada.",
     true, kPageGraphics},
    {"Visual", "WaterSmoothness", &C::waterSmoothness, 0.0f, 1.5f, 0.01f, "%.2f", "", "Suavidade da água", nullptr,
     "Suaviza a superfície da água e une gotas vizinhas em corpos mais macios.", false, kPageGraphics},
    {"Visual", "EdgeSoftness", &C::edgeSoftness, 0.0f, 1.0f, 0.01f, "%.2f", "", "Borda das gotas", nullptr,
     "Define a borda das gotas: valores baixos mostram uma linha de contato nítida e escura; valores altos, uma borda suave.",
     false, kPageGraphics},
    {"Visual", "NightGlare", &C::nightGlare, 0.0f, 2.0f, 0.01f, "%.2f", "", "Halos à noite", nullptr,
     "Halos ao redor das luzes vistas através do vidro molhado, à noite.", false, kPageGraphics},
    {"Visual", "FocusBlur", &C::focusBlur, 0.0f, 1.0f, 0.01f, "%.2f", "", "Desfoque de foco", nullptr,
     "Simula o foco dos olhos na estrada: em 0, as gotas ficam nítidas como numa câmera; em 1, suaves.", false, kPageGraphics},
    {"Visual", "VehicleSpray", &C::vehicleSpray, 0.0f, 2.0f, 0.01f, "%.2f", "×", "Spray de outros veículos", nullptr,
     "Água que o veículo à frente levanta da pista e joga no seu vidro: mais de caminhões e ônibus, quanto mais rápido ele vai e mais "
     "perto você está, e só com água na pista (continua um pouco depois que a chuva para). 0 desliga: nada disso roda. 1 é o nível "
     "físico estimado, 2 o dobro. Só na aparência NOVA da chuva.", false, kPageGraphics},
    {"Visual", "GpuBudgetMs", &C::gpuBudgetMs, 0.25f, 10.0f, 0.05f, "%.2f", "ms", "Orçamento de GPU", nullptr,
     "Tempo de GPU por quadro que a qualidade automática procura respeitar.", false, kPageGraphics},
    // ÁGUA
    {"Rain", "DropDensity", &C::dropDensity, 0.0f, 3.0f, 0.01f, "%.2f", "×", "Densidade de gotas", nullptr,
     "Multiplica a quantidade de gotas que atingem o vidro. Em 0, nenhuma gota nova cai.", false, kPageWater},
    {"Rain", "DropSize", &C::dropSize, 0.25f, 3.0f, 0.01f, "%.2f", "×", "Tamanho das gotas", nullptr,
     "Multiplica o tamanho das gotas que se depositam no vidro.", false, kPageWater},
    {"Rain", "SmallDroplets", &C::smallDroplets, 0.0f, 2.0f, 0.01f, "%.2f", "×", "Microgotas", nullptr,
     "Quantidade de gotículas finas da chuva e dos respingos, que se acumulam onde pouca água escorre.", false, kPageWater},
    {"Rain", "TrafficSpray", &C::trafficSpray, 0.0f, 2.0f, 0.01f, "%.2f", "×", "Spray de outros veículos", nullptr,
     "Água que um veículo vindo na contramão joga no vidro na chuva: mais de um caminhão, quanto mais rápido e mais perto ele passa, "
     "e uma névoa que tira a visão por um instante. Em 0, desligado.", false, kPageRain},
    {"Rain", "ImpactMarks", &C::impactMarks, 0.0f, 1.0f, 0.01f, "%.2f", "", "Marca do impacto", nullptr,
     "Em 1, cada gota deixa no vidro a marca do seu impacto: alongada com o caminhão parado e, em velocidade, uma lâmina fina "
     "que se espalha, escorre e se rompe. Em 0, todas nascem redondas e iguais.", false, kPageWater},
    {"Rain", "TrailDroplets", &C::trailDroplets, 0.0f, 1.0f, 0.01f, "%.2f", "", "Gotículas do rastro", nullptr,
     "Gotículas que uma gota deixa para trás ao escorrer. Elas ficam presas no vidro, somem aos poucos e a palheta as limpa.", false, kPageWater},
    {"Rain", "TrailLifetime", &C::trailLifetime, 1.0f, 120.0f, 1.0f, "%.0f", "s", "Duração dos rastros", nullptr,
     "Por quantos segundos o rastro deixado por uma gota continua molhado.", false, kPageWater},
    {"Rain", "Evaporation", &C::evaporation, 0.0f, 1.0f, 0.01f, "%.2f", "", "Evaporação", nullptr,
     "Velocidade com que o vidro seca, sobretudo depois que a chuva para; durante a chuva as gotículas finas também secam.", false, kPageWater},
    {"Rain", "Gravity", &C::gravity, 0.0f, 2.0f, 0.01f, "%.2f", "×", "Gravidade", nullptr,
     "Força com que a gravidade puxa a água para baixo. O valor 1 é o comportamento real; em 0, a água não escorre sozinha.",
     false, kPageWater},
    {"Rain", "Adhesion", &C::adhesion, 0.05f, 2.0f, 0.01f, "%.2f", "", "Aderência ao vidro", nullptr,
     "Quanto a água se prende ao vidro. O padrão (0,75) corresponde a um vidro comum já desgastado; valores menores imitam vidro "
     "tratado com repelente de chuva.", false, kPageWater},
    {"Rain", "SurfaceTension", &C::surfaceTension, 0.2f, 1.5f, 0.01f, "%.2f", "", "Tensão superficial", nullptr,
     "Tensão superficial da água (padrão 0,8). Valores maiores formam gotas mais redondas e altas.", false, kPageWater},
    {"Rain", "WaterAccumulation", &C::waterAccumulation, 0.0f, 3.0f, 0.01f, "%.2f", "×", "Acúmulo de película", nullptr,
     "Quanto a película de água se forma no vidro em chuva forte. Em 0, não há película.", false, kPageWater},
    // VENTO E AR
    {"Weather", "WindSpeed", &C::windSpeed, 0.0f, 30.0f, 0.1f, "%.1f", "m/s", "Velocidade do vento", nullptr,
     "Velocidade média do vento simulado pelo mod. O jogo não fornece dados de vento, então este valor é sempre a base.",
     false, kPageWind},
    {"Weather", "WindDirection", &C::windDirection, 0.0f, 360.0f, 1.0f, "%.0f", "°", "Direção do vento", nullptr,
     "Direção de onde o vento sopra: 0° norte, 90° leste, 180° sul e 270° oeste. Também pode ser ajustada arrastando a bússola "
     "(com Shift, em passos de 15°).", false, kPageWind},
    {"Weather", "Gustiness", &C::gustiness, 0.0f, 1.0f, 0.01f, "%.2f", "", "Rajadas", nullptr,
     "Intensidade das rajadas aleatórias, que variam a velocidade e a direção do vento.", false, kPageWind},
    {"Weather", "StormWind", &C::stormWind, 0.0f, 20.0f, 0.1f, "%.1f", "m/s", "Vento na tempestade", "Vento na tempestade",
     "Vento somado à base durante tempestades. Em chuva fraca ou moderada nada é somado; a partir da chuva forte (intensidade "
     "0,6), o acréscimo cresce até este valor.", false, kPageWind},
    {"Rain", "WindInfluence", &C::windInfluence, 0.0f, 3.0f, 0.01f, "%.2f", "×", "Influência do vento", nullptr,
     "Quanto o vento move a água no vidro e inclina a chuva. Em 0, o vento não tem efeito.", false, kPageWind},
    {"Rain", "SpeedInfluence", &C::speedInfluence, 0.0f, 3.0f, 0.01f, "%.2f", "×", "Influência da velocidade", nullptr,
     "Quanto o ar gerado pelo movimento do caminhão empurra a água para cima e para os lados. Em 0, a velocidade não altera a "
     "água.", false, kPageWind},
    // LIMPADORES
    {"Wipers", "Residue", &C::wiperResidue, 0.0f, 1.0f, 0.01f, "%.2f", "", "Resíduo", nullptr,
     "Rastro branco que as palhetas deixam depois de cada passada, na origem Manual: em 0 nada; quanto maior, mais forte e mais "
     "duradouro. Filetes de água e faixas sem limpar vêm do desgaste. Só muda a aparência: o caminhão não é danificado.", false, kPageWipers},
    {"Wipers", "BladeWear", &C::bladeWear, 0.0f, 1.0f, 0.01f, "%.2f", "", "Desgaste", nullptr,
     "Desgaste das palhetas na origem Manual: em 0 a palheta é nova; quanto maior, mais película, fileiras de gotículas e faixas sem "
     "limpar ela deixa. Só muda a aparência: o caminhão não é danificado.", false, kPageWipers},
    // VIDROS
    {"Glass", "Distance", &C::glassDistance, 0.4f, 2.5f, 0.01f, "%.2f", "m", "Distância até o vidro", nullptr,
     "Distância dos olhos do motorista até o para-brisa, na direção do olhar.", false, kPageGlass},
    {"Glass", "Rake", &C::glassRake, 0.0f, 60.0f, 0.1f, "%.1f", "°", "Inclinação", nullptr,
     "Inclinação do para-brisa em relação à vertical.", false, kPageGlass},
    {"Glass", "Width", &C::glassWidth, 0.8f, 3.5f, 0.01f, "%.2f", "m", "Largura", nullptr, "Largura do para-brisa.", false, kPageGlass},
    {"Glass", "Height", &C::glassHeight, 0.4f, 2.0f, 0.01f, "%.2f", "m", "Altura", nullptr, "Altura do para-brisa, medida ao longo do vidro.",
     false, kPageGlass},
    {"Glass", "Bottom", &C::glassBottom, -1.5f, 0.5f, 0.01f, "%.2f", "m", "Borda inferior", nullptr,
     "Altura da borda inferior do vidro em relação aos olhos. Valores negativos ficam abaixo dos olhos.", true, kPageGlass},
    {"Glass", "CenterX", &C::glassCenterX, -1.5f, 1.5f, 0.01f, "%.2f", "m", "Deslocamento lateral", nullptr,
     "Deslocamento do centro do vidro em relação ao motorista: positivo para a direita, negativo para a esquerda.", true, kPageGlass},
    // SISTEMA
    {"Glass", "CabinDepth", &C::cabinDepth, 0.0f, 5.0f, 0.05f, "%.2f", "m", "Profundidade da cabine", nullptr,
     "Sem o vidro do jogo, superfícies mais próximas que esta distância (painel, colunas, teto) não recebem água. Em 0, fica "
     "desativado.", false, kPageGraphics},
    // CLIMA
    {"Climate", "FogStrength", &C::fogStrength, 0.0f, 2.0f, 0.01f, "%.2f", "×", "Espessura do embaçado", nullptr,
     "Quão denso fica o embaçado na face interna do vidro quando chove e o ar-condicionado está desligado. Em 0, o vidro não embaça.",
     false, kPageClimate},
    {"Climate", "FogSpeed", &C::fogSpeed, 0.25f, 4.0f, 0.01f, "%.2f", "×", "Velocidade do embaçado", nullptr,
     "Com que rapidez o vidro embaça e desembaça. Em 1, o ritmo normal; valores altos aceleram os dois.", false, kPageClimate},
    {"Climate", "AcIntensity", &C::acIntensity, 0.25f, 1.0f, 0.05f, "%.2f", "", "Intensidade do ar", nullptr,
     "Força do ventilador do ar-condicionado. Em 1 (o padrão), ele gira no máximo: desembaça o vidro mais rápido e faz mais barulho. "
     "Mais baixo, gira mais devagar: o som fica mais baixo e mais grave, e o ar alcança menos do vidro e desembaça mais devagar. O "
     "Volume do ar continua ajustando o volume geral.", false, kPageClimate},
    {"Climate", "AcVolume", &C::acVolume, 0.0f, 1.0f, 0.01f, "%.2f", "", "Volume do ar", nullptr,
     "Volume do som do ar saindo das saídas de ventilação. O padrão é bem discreto, abaixo do som do motor. Em 0, silencioso.",
     false, kPageClimate},
    {"Dirt", "Volume", &C::washerVolume, 0.0f, 1.0f, 0.01f, "%.2f", "", "Volume do borrifador", nullptr,
     "Volume do som da bomba e do spray. Em 0, silencioso.", false, kPageDirt},
    {"Dirt", "Spray", &C::washerSpray, 0.2f, 1.5f, 0.05f, "%.2f", "×", "Força do jato", nullptr,
     "Quanto o jato de água aparece no vidro. Menor: névoa mais leve.", false, kPageDirt},
    {"Dirt", "Amount", &C::dirtAmount, 0.25f, 3.0f, 0.05f, "%.2f", "×", "Quanto suja", nullptr,
     "Com que rapidez a poeira se acumula no para-brisa enquanto você roda. Em 1, começa a aparecer depois de uns 20 km.", false, kPageDirt},
};

constexpr BoolField kBools[] = {
    {"General", "Enabled", &C::enabled, "Mod ligado",
     "Liga ou desliga o mod por completo. Desligado, nada é simulado nem desenhado; o painel e o atalho continuam disponíveis.",
     kPageSystem},
    {"General", "RainSimulation", &C::rainSimulation, "Água no vidro",
     "Simula e desenha a água nos vidros. Ao desligar, a chuva do mod para e o vidro seca. Para desligar o mod inteiro, use a "
     "chave MOD no topo.", kPageRain},
    {"Visual", "DynamicQuality", &C::dynamicQuality, "Qualidade automática",
     "Reduz a qualidade quando o mod passa do orçamento de GPU por 5 segundos e volta a aumentá-la após 60 segundos com folga, "
     "sem ultrapassar a qualidade escolhida. Cada mudança reinicia a água no vidro.", kPageGraphics},
    {"Visual", "BusPassengerWindows", &C::busPassengerWindows, "Janelas dos passageiros",
     "Simula a água nas janelas dos passageiros dos ônibus. Custa tempo de GPU (cerca de 1 ms no MAN Lion's Coach olhando para "
     "elas). Desligada, essas janelas mostram as gotas do próprio jogo. O para-brisa, as janelas das portas e os caminhões não "
     "mudam.", kPageGraphics},
    {"Weather", "ControlGameWeather", &C::controlGameWeather, "Controlar o clima do jogo",
     "Permite que os botões abaixo alterem o clima do jogo por comandos de console. Funciona apenas no modo um jogador; no "
     "TruckersMP nenhum comando é enviado.", kPageRain},
    {"Weather", "WindFollowsRain", &C::windFollowsRain, "Acompanhar a chuva",
     "Em chuva forte, o vento se intensifica automaticamente, somando até o valor de Vento na tempestade, com rajadas mais fortes. "
     "Em chuva fraca e moderada, permanece apenas o vento base.", kPageWind},
    {"Glass", "AutoCalibrate", &C::autoCalibrate, "Calibração automática",
     "Mede o para-brisa e as janelas de cada caminhão a partir do próprio jogo. Desligada, vale a geometria definida ao lado.",
     kPageGlass},
    {"Glass", "SideWindows", &C::sideWindows, "Janelas laterais",
     "Aplica água também nas janelas das portas. Requer a calibração automática e o uso do vidro do jogo.", kPageGraphics},
    {"Glass", "OtherWindows", &C::otherWindows, "Teto e janelas inferiores",
     "Aplica água no vidro do teto e nas janelas inferiores das portas, quando o caminhão possui.", kPageGraphics},
    {"Glass", "UseGameGlass", &C::useGameGlass, "Usar o vidro do jogo",
     "Coloca água apenas onde o caminhão realmente tem vidro, com base no próprio desenho do jogo. Necessário para as janelas "
     "laterais.", kPageGraphics},
    {"Advanced", "CoverDetection", &C::coverDetection, "Detectar cobertura",
     "Interrompe a queda de novas gotas sob pontes, em túneis e em áreas onde o jogo não faz chover. A água que já está no vidro "
     "permanece.", kPageRain},
    {"Advanced", "HotReload", &C::hotReload, "Recarregar ao editar",
     "Recarrega automaticamente o arquivo de configuração quando ele é alterado fora do jogo.", kPageSystem},
    {"Debug", "Enabled", &C::debugMode, "Modo de depuração", "Libera o HUD de estatísticas, os vetores de força e as visualizações internas.",
     kPageDiagnostics},
    {"Debug", "ShowStats", &C::showStats, "HUD", "Janela compacta com FPS, custo e estado, visível com o painel fechado.", kPageDiagnostics},
    {"Debug", "ShowVectors", &C::showVectors, "Vetores",
     "Exibe as forças que movem a água (gravidade, inércia, ar e vento) e o ângulo da chuva.", kPageDiagnostics},
    {"Debug", "FixedSeed", &C::fixedSeed, "Semente de teste",
     "Usa sempre a mesma semente, para testes reproduzíveis. Passa a valer na próxima vez que o jogo for aberto.", kPageDiagnostics},
    {"Debug", "TestHarness", &C::testHarness, "Automação de testes",
     "Interface de arquivos usada pelos scripts de teste. Mantenha desligada fora dos testes.", kPageDiagnostics},
    {"Debug", "FrameDiagnostics", &C::frameDiagnostics, "Quadros no log",
     "Registra no log, uma vez por sessão, a estrutura dos passes de renderização do jogo.", kPageDiagnostics},
    {"Climate", "InteriorFog", &C::interiorFog, "Embaçado interno",
     "Vem desligado. Ligado: na chuva o vidro embaça por dentro aos poucos, até você ligar o ar-condicionado do mod (atalho abaixo), que "
     "desembaça a partir das saídas de ar. Desligado: o vidro não embaça e o ar-condicionado não existe - nem atalho, nem som.",
     kPageClimate},
    {"Climate", "AcStartsOn", &C::acStartsOn, "Ar ligado ao iniciar",
     "Começa cada sessão com o ar-condicionado ligado. O jogo não tem ar-condicionado próprio: este é um controle do mod.", kPageClimate},
    {"Climate", "FogHint", &C::fogHint, "Aviso do embaçado",
     "Na primeira vez que o vidro embaça em cada sessão, mostra na tela por alguns segundos o atalho do ar-condicionado.", kPageClimate},
    {"Dirt", "Enabled", &C::dirtEnabled, "Vidro sujo", "Poeira da estrada no para-brisa, limpa com o borrifador e o limpador.", kPageDirt},
    {"Dirt", "Insects", &C::dirtInsects, "Insetos", "Insetos grudam no vidro em velocidade; saem com o borrifador e o limpador.", kPageDirt},
    {"Dirt", "Birds", &C::dirtBirds, "Cocô de passarinho", "Passarinho suja o vidro, rodando ou parado. Sai em três borrifadas com o limpador.", kPageDirt},
    {"Dirt", "SideWindows", &C::dirtSideWindows, "Poeira nos vidros laterais", "Os vidros das portas também pegam poeira.", kPageDirt},
    {"Dirt", "CleanOnRefuel", &C::dirtCleanOnRefuel, "Lavar o vidro no posto", "Ao abastecer parado, o vidro inteiro é lavado.", kPageDirt},
    {"Dirt", "Tank", &C::washerTank, "Reservatório de água", "A água do borrifador acaba depois de 40 apertos. Abastecer o caminhão enche de novo.", kPageDirt},
    {"Dirt", "DirtRoad", &C::dirtRoad, "Poeira na estrada de chão", "Na terra e no cascalho o vidro suja bem mais rápido.", kPageDirt},
    {"Dirt", "AutoWipe", &C::washerWipes, "Limpador junto", "O borrifador liga o limpador por algumas passadas e desliga. Usa a tecla do limpador que está no jogo.", kPageDirt},
    {"Dirt", "Sound", &C::washerSound, "Som do borrifador", "Motorzinho da bomba e o chiado da água ao apertar o atalho do borrifador.", kPageDirt},
};

template <class E> int GetEnum(const Config& c, E Config::*m) { return static_cast<int>(c.*m); }

constexpr int kQualityValues[] = {0, 1, 2, 3, 4};
constexpr const char* kQualityLabels[] = {"BAIXA", "MÉDIA", "ALTA", "ULTRA", "EXPERIMENTAL"};
constexpr int kStrengthValues[] = {0, 1, 2};
constexpr const char* kStrengthLabels[] = {"SUTIL", "MÉDIA", "FORTE"};
constexpr int kCrackValues[] = {0, 1, 2};
constexpr const char* kCrackLabels[] = {"NÃO", "SIM", "AUTOMÁTICO"};
constexpr int kRainSourceValues[] = {0, 1};
constexpr const char* kRainSourceLabels[] = {"JOGO", "MANUAL"};
constexpr int kPresetValues[] = {0, 1, 2, 3, 4, 5};
constexpr const char* kPresetLabels[] = {"AUTOMÁTICO", "LIMPO", "NUBLADO", "CHUVA", "TEMPESTADE", "PERSONALIZADO"};
constexpr int kWiperSourceValues[] = {0, 1, 2};
constexpr const char* kWiperSourceLabels[] = {"JOGO", "MANUAL", "DESLIGADOS"};
constexpr int kWiperSpeedValues[] = {0, 1, 2};
constexpr const char* kWiperSpeedLabels[] = {"INTERMITENTE", "LENTA", "RÁPIDA"};
constexpr int kGameDropsValues[] = {static_cast<int>(GameDrops::Hide), static_cast<int>(GameDrops::Keep)};
constexpr const char* kGameDropsLabels[] = {"OCULTAR", "MANTER"};
constexpr int kWaterLookValues[] = {static_cast<int>(WaterLook::Reference), static_cast<int>(WaterLook::Classic)};
constexpr const char* kWaterLookLabels[] = {"Newest", "Legacy"}; // product names: the same in every language
constexpr int kInjectionValues[] = {0, 1, 2};
constexpr const char* kInjectionLabels[] = {"AUTO", "ANTES DO HUD", "NO FINAL"};
constexpr int kDebugViewValues[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
constexpr const char* kDebugViewLabels[] = {"Nenhuma",   "Altura das gotas", "Película", "Microgotas", "Máscara", "UV do vidro",
                                            "Profundidade", "Cobertura",     "Vidro do jogo", "Contato", "Refração", "Gotículas",
                                            "Passada da palheta", "Lâmina d'água", "Desvio da refração"};

const EnumField kEnums[] = {
    {"Visual", "Quality", [](const Config& c) { return GetEnum(c, &C::quality); }, [](Config& c, int v) { c.quality = static_cast<Quality>(v); },
     5, kQualityValues, kQualityLabels, "Qualidade",
     "Quantidade de gotas e resolução da simulação. Alterar reinicia a água no vidro. Ultra e Experimental dão preferência à aparência "
     "sobre o desempenho (o Experimental ainda mais) e o Experimental pode ser instável; Baixa, Média e Alta mantêm o desempenho.", kPageGraphics},
    {"Visual", "WaterLook", [](const Config& c) { return GetEnum(c, &C::waterLook); },
     [](Config& c, int v) { c.waterLook = static_cast<WaterLook>(v); }, 2, kWaterLookValues, kWaterLookLabels, "Aparência da água",
     "Newest: a água nova, com gotas de contorno nítido que acendem com as luzes da cena. Legacy: a água antiga, cada gota uma pequena "
     "lente desfocada. A troca é imediata e não mexe na água que já está no vidro.", kPageGraphics},
    {"Weather", "RainSource", [](const Config& c) { return GetEnum(c, &C::rainSource); },
     [](Config& c, int v) { c.rainSource = static_cast<RainSource>(v); }, 2, kRainSourceValues, kRainSourceLabels, "Fonte",
     "Define de onde vem a intensidade da chuva. Jogo acompanha o clima do jogo automaticamente; Manual mantém a intensidade "
     "definida abaixo, qualquer que seja o clima.", kPageRain},
    {"Weather", "WeatherPreset", [](const Config& c) { return GetEnum(c, &C::weatherPreset); },
     [](Config& c, int v) { c.weatherPreset = static_cast<WeatherPreset>(v); }, 6, kPresetValues, kPresetLabels, "Clima",
     "Clima solicitado ao jogo por comandos de console.", kPageRain},
    {"Wipers", "Source", [](const Config& c) { return GetEnum(c, &C::wiperSource); },
     [](Config& c, int v) { c.wiperSource = static_cast<WiperSource>(v); }, 3, kWiperSourceValues, kWiperSourceLabels, "Origem",
     "Jogo: os limpadores seguem a alavanca do jogo. Manual: palhetas simuladas pelo mod funcionam sem parar, na velocidade "
     "escolhida. Desligados: nada limpa o vidro.", kPageWipers},
    {"Wipers", "Speed", [](const Config& c) { return GetEnum(c, &C::wiperSpeed); },
     [](Config& c, int v) { c.wiperSpeed = static_cast<WiperSpeed>(v); }, 3, kWiperSpeedValues, kWiperSpeedLabels, "Velocidade",
     "Velocidade das palhetas na origem Manual. Na origem Jogo, só é usada quando a posição da alavanca não pode ser lida.",
     kPageWipers},
    {"Wipers", "ResidueSource", [](const Config& c) { return GetEnum(c, &C::residueSource); },
     [](Config& c, int v) { c.residueSource = static_cast<BladeWearSource>(v); }, 2, kRainSourceValues, kRainSourceLabels, "Resíduo das palhetas",
     "De onde vem o resíduo das palhetas. Jogo: acompanha o dano da cabine do caminhão, até o conserto. Manual: usa o valor abaixo, "
     "qualquer que seja o estado do caminhão.", kPageWipers},
    {"Wipers", "BladeWearSource", [](const Config& c) { return GetEnum(c, &C::bladeWearSource); },
     [](Config& c, int v) { c.bladeWearSource = static_cast<BladeWearSource>(v); }, 2, kRainSourceValues, kRainSourceLabels, "Desgaste das palhetas",
     "De onde vem o desgaste das palhetas. Jogo: acompanha o dano da cabine do caminhão, até o conserto. Manual: usa o valor abaixo, "
     "qualquer que seja o estado do caminhão.", kPageWipers},
    {"Glass", "GameDrops", [](const Config& c) { return GetEnum(c, &C::gameDrops); },
     [](Config& c, int v) { c.gameDrops = static_cast<GameDrops>(v); }, 2, kGameDropsValues, kGameDropsLabels, "Gotas do jogo",
     "Gotas que o próprio jogo desenha no vidro: ocultas enquanto o mod desenha a água, ou mantidas por baixo.", kPageGraphics},
    {"Advanced", "InjectionPoint", [](const Config& c) { return GetEnum(c, &C::injectionPoint); },
     [](Config& c, int v) { c.injectionPoint = static_cast<InjectionPoint>(v); }, 3, kInjectionValues, kInjectionLabels, "Composição",
     "Momento em que a água entra na imagem. Auto: antes do HUD, com o final como alternativa. Antes do HUD: somente nesse "
     "ponto. No final: sobre tudo, inclusive HUD e menus.", kPageGraphics},
    {"Debug", "View", [](const Config& c) { return GetEnum(c, &C::debugView); },
     [](Config& c, int v) { c.debugView = static_cast<DebugView>(v); }, 15, kDebugViewValues, kDebugViewLabels, "Visualização",
     "Exibe uma camada interna da simulação no lugar da imagem normal.", kPageDiagnostics},
    {"Dirt", "Strength", [](const Config& c) { return GetEnum(c, &C::dirtStrength); },
     [](Config& c, int v) { c.dirtStrength = static_cast<DirtStrength>(v); }, 3, kStrengthValues, kStrengthLabels, "Força da sujeira",
     "Quanto a poeira aparece no vidro.", kPageDirt},
    {"Dirt", "Crack", [](const Config& c) { return GetEnum(c, &C::crackMode); },
     [](Config& c, int v) { c.crackMode = static_cast<CrackMode>(v); }, 3, kCrackValues, kCrackLabels, "Vidro trincado",
     "Automático: trinca numa batida e só some no conserto. Se usar o TM True Realism, deixe em Não.", kPageDirt},
};

constexpr OtherField kOthers[] = {
    {"General", "MenuHotkey", kPageSystem},
    {"General", "MenuHotkey2", kPageSystem},
    {"General", "LogLevel", kPageSystem},
    {"General", "Language", kPageSystem},
    {"Rain", "RandomSeed", kPageWater},
    {"Debug", "DebugSeed", kPageDiagnostics},
    {"Climate", "AcHotkey", kPageClimate},
    {"Dirt", "WasherHotkey", kPageDirt},
};

// English, index for index with the tables above (EnglishTextsMatch checks the keys).
struct TextEn {
    const char* section;
    const char* key;
    const char* label;
    const char* labelIdle;
    const char* tip;
};

constexpr TextEn kFloatsEn[] = {
    {"Rain", "Intensity", "Intensity", "Intensity (fallback)",
     "Rain intensity used by the Manual source. With the Game source it is only used when the game's weather cannot be read. "
     "For reference: 0.1 drizzle, 0.3 light rain, 0.5 moderate, 0.75 heavy and 1 storm."},
    {"Weather", "RainTransition", "Transition", nullptr,
     "Time, in seconds, that the rain on the glass takes to build up or ease off when the intensity changes."},
    {"Advanced", "CoverSensitivity", "Reach", nullptr,
     "Maximum height of a structure above the truck for it to count as cover, from 4 m (0) to 16 m (1)."},
    {"Visual", "Refraction", "Refraction", nullptr, "Strength of the lens effect of the drops. A value of 1 matches the real refraction of water."},
    {"Visual", "Distortion", "Distortion", nullptr, "How much the water film and trails distort the view through the glass."},
    {"Visual", "Reflection", "Reflection", nullptr, "Reflection of the cabin and surroundings on the water surface."},
    {"Visual", "Specular", "Light glints", nullptr, "Glints of strong lights, such as headlights and the sun, seen through the drops."},
    {"Visual", "LensBlur", "Blur in the drop", nullptr,
     "Sharpness of the image seen through each drop. Negative values make it sharper, positive values blurrier."},
    {"Visual", "WaterSmoothness", "Water smoothness", nullptr, "Smooths the water surface and blends neighbouring drops into softer bodies."},
    {"Visual", "EdgeSoftness", "Drop edges", nullptr,
     "Controls the drop edges: low values give a sharp, dark contact line; high values a soft edge."},
    {"Visual", "NightGlare", "Night halos", nullptr, "Halos around lights seen through wet glass at night."},
    {"Visual", "FocusBlur", "Focus blur", nullptr,
     "Simulates the eyes focusing on the road: at 0 the drops are sharp, as on a camera; at 1 they are soft."},
    {"Visual", "VehicleSpray", "Spray from other vehicles", nullptr,
     "Water the vehicle ahead lifts off the road onto your glass: more from trucks and buses, the faster it goes and the closer you are, "
     "and only with water on the road (it lasts a little after the rain stops). 0 turns it off: none of it runs. 1 is the estimated "
     "physical level, 2 twice that. NEW rain look only."},
    {"Visual", "GpuBudgetMs", "GPU budget", nullptr, "GPU time per frame that automatic quality aims to stay within."},
    {"Rain", "DropDensity", "Drop density", nullptr, "Multiplies the number of drops that hit the glass. At 0, no new drops land."},
    {"Rain", "DropSize", "Drop size", nullptr, "Multiplies the size of the drops that settle on the glass."},
    {"Rain", "SmallDroplets", "Micro droplets", nullptr, "Amount of fine droplets from the rain and its splashes, which gather where little water runs."},
    {"Rain", "TrafficSpray", "Spray from traffic", nullptr,
     "Water a vehicle passing the other way throws on the glass in rain: more from a truck, the faster and nearer it passes, with a "
     "mist that takes the view for a moment. At 0, off."},
    {"Rain", "ImpactMarks", "Impact marks", nullptr,
     "At 1, each drop leaves the mark of its impact on the glass: elongated with the truck stopped and, at speed, a thin sheet "
     "that spreads, runs and breaks up. At 0, all of them appear round and alike."},
    {"Rain", "TrailDroplets", "Trail droplets", nullptr,
     "Droplets a drop leaves behind as it runs. They stay pinned to the glass, fade slowly and the wiper clears them."},
    {"Rain", "TrailLifetime", "Trail lifetime", nullptr, "How many seconds the trail left by a drop stays wet."},
    {"Rain", "Evaporation", "Evaporation", nullptr, "How quickly the glass dries, mostly after the rain stops; while it rains, the fine droplets dry too."},
    {"Rain", "Gravity", "Gravity", nullptr,
     "How strongly gravity pulls the water down. A value of 1 is the real behaviour; at 0 the water does not run on its own."},
    {"Rain", "Adhesion", "Adhesion to glass", nullptr,
     "How strongly water clings to the glass. The default (0.75) matches ordinary, weathered glass; lower values imitate glass "
     "treated with a rain repellent."},
    {"Rain", "SurfaceTension", "Surface tension", nullptr, "Surface tension of the water (default 0.8). Higher values make rounder, taller drops."},
    {"Rain", "WaterAccumulation", "Film build-up", nullptr, "How much water film builds up on the glass in heavy rain. At 0 there is no film."},
    {"Weather", "WindSpeed", "Wind speed", nullptr,
     "Average speed of the wind simulated by the mod. The game provides no wind data, so this value is always the base."},
    {"Weather", "WindDirection", "Wind direction", nullptr,
     "Direction the wind blows from: 0° north, 90° east, 180° south and 270° west. You can also drag the compass (hold Shift "
     "for 15° steps)."},
    {"Weather", "Gustiness", "Gusts", nullptr, "Strength of the random gusts, which vary the wind's speed and direction."},
    {"Weather", "StormWind", "Storm wind", "Storm wind",
     "Wind added to the base during storms. Nothing is added in light or moderate rain; from heavy rain (intensity 0.6) the "
     "addition grows up to this value."},
    {"Rain", "WindInfluence", "Wind influence", nullptr, "How much the wind moves the water on the glass and slants the rain. At 0 the wind has no effect."},
    {"Rain", "SpeedInfluence", "Speed influence", nullptr,
     "How much the airflow from the moving truck pushes the water up and sideways. At 0, speed does not affect the water."},
    {"Wipers", "Residue", "Residue", nullptr, "White smear the blades leave behind after each pass, with the Manual source: at 0 none; the higher, the stronger it "
                                              "is and the longer it lasts. Lines of water and unwiped bands come from the wear. Looks only: the truck is not damaged."},
    {"Wipers", "BladeWear", "Wear", nullptr, "Blade wear with the Manual source: at 0 the blade is new; the higher, the more film, rows of droplets and unwiped "
                                             "bands it leaves. Looks only: the truck is not damaged."},
    {"Glass", "Distance", "Distance to glass", nullptr, "Distance from the driver's eyes to the windshield, along the line of sight."},
    {"Glass", "Rake", "Rake", nullptr, "Tilt of the windshield from vertical."},
    {"Glass", "Width", "Width", nullptr, "Width of the windshield."},
    {"Glass", "Height", "Height", nullptr, "Height of the windshield, measured along the glass."},
    {"Glass", "Bottom", "Bottom edge", nullptr, "Height of the bottom edge of the glass relative to the eyes. Negative values are below eye level."},
    {"Glass", "CenterX", "Lateral offset", nullptr, "Offset of the glass centre from the driver: positive to the right, negative to the left."},
    {"Glass", "CabinDepth", "Cabin depth", nullptr,
     "Without the game's glass, surfaces closer than this distance (dashboard, pillars, roof) never receive water. 0 turns it off."},
    {"Climate", "FogStrength", "Fog thickness", nullptr,
     "How dense the fog on the inside of the glass gets when it rains and the air conditioning is off. At 0 the glass never fogs."},
    {"Climate", "FogSpeed", "Fog speed", nullptr,
     "How fast the glass fogs up and clears. 1 is the normal pace; higher values speed up both."},
    {"Climate", "AcIntensity", "Fan speed", nullptr,
     "How hard the air conditioning's fan blows. At 1 (the default) it runs at full speed: the glass clears fastest and the air is "
     "loudest. Lower, the fan turns slower: its sound gets quieter and deeper, and its air reaches less of the glass and clears it more "
     "slowly. Air volume still sets the overall volume."},
    {"Climate", "AcVolume", "Air volume", nullptr,
     "Volume of the sound of air coming out of the vents. The default is very discreet, well below the engine sound. At 0 it is silent."},
    {"Dirt", "Volume", "Washer volume", nullptr, "Volume of the pump and spray sound. At 0 it is silent."},
    {"Dirt", "Spray", "Jet strength", nullptr, "How strongly the washer's jet shows on the glass. Lower: a lighter mist."},
    {"Dirt", "Amount", "How much dirt", nullptr, "How fast dust settles on the windshield as you drive. At 1 it starts to show after about 20 km."},
};

constexpr TextEn kBoolsEn[] = {
    {"General", "Enabled", "Mod enabled", nullptr,
     "Turns the whole mod on or off. When off, nothing is simulated or drawn; the panel and hotkey remain available."},
    {"General", "RainSimulation", "Water on the glass", nullptr,
     "Simulates and draws the water on the windows. When off, the mod's rain stops and the glass dries. To turn off the whole "
     "mod, use the MOD switch at the top."},
    {"Visual", "DynamicQuality", "Automatic quality", nullptr,
     "Lowers the quality when the mod exceeds the GPU budget for 5 seconds and raises it again after 60 seconds with headroom, "
     "never above the chosen quality. Each change restarts the water on the glass."},
    {"Visual", "BusPassengerWindows", "Passenger windows", nullptr,
     "Simulates the water on a bus's passenger windows. Costs GPU time (about 1 ms on the MAN Lion's Coach looking at them). When "
     "off, those windows show the game's own drops. The windshield, the door windows and the trucks do not change."},
    {"Weather", "ControlGameWeather", "Control the game's weather", nullptr,
     "Lets the buttons below change the game's weather through console commands. Single player only; no command is sent in "
     "TruckersMP."},
    {"Weather", "WindFollowsRain", "Follow the rain", nullptr,
     "In heavy rain the wind strengthens automatically, adding up to the Storm wind value with stronger gusts. In light and "
     "moderate rain only the base wind applies."},
    {"Glass", "AutoCalibrate", "Automatic calibration", nullptr,
     "Measures each truck's windshield and windows from the game itself. When off, the geometry set alongside is used."},
    {"Glass", "SideWindows", "Side windows", nullptr, "Also applies water to the door windows. Requires automatic calibration and the game's glass."},
    {"Glass", "OtherWindows", "Roof and lower windows", nullptr, "Applies water to the roof glass and lower door windows, when the truck has them."},
    {"Glass", "UseGameGlass", "Use the game's glass", nullptr,
     "Places water only where the truck actually has glass, based on the game's own rendering. Required for the side windows."},
    {"Advanced", "CoverDetection", "Detect cover", nullptr,
     "Stops new drops under bridges, in tunnels and in areas where the game has no rain. Water already on the glass stays."},
    {"Advanced", "HotReload", "Reload on edit", nullptr, "Automatically reloads the configuration file when it is changed outside the game."},
    {"Debug", "Enabled", "Debug mode", nullptr, "Enables the statistics HUD, the force vectors and the internal views."},
    {"Debug", "ShowStats", "HUD", nullptr, "Compact window with FPS, cost and status, shown while the panel is closed."},
    {"Debug", "ShowVectors", "Vectors", nullptr, "Shows the forces that move the water (gravity, inertia, air and wind) and the rain angle."},
    {"Debug", "FixedSeed", "Test seed", nullptr, "Always uses the same seed, for reproducible tests. Takes effect the next time the game starts."},
    {"Debug", "TestHarness", "Test automation", nullptr, "File interface used by the test scripts. Keep it off outside of testing."},
    {"Debug", "FrameDiagnostics", "Frames in the log", nullptr, "Logs the structure of the game's render passes once per session."},
    {"Climate", "InteriorFog", "Interior fog", nullptr,
     "Off by default. On: in rain the glass fogs up inside little by little, until you switch on the mod's air conditioning (hotkey below), "
     "which clears it from the vents. Off: the glass never fogs and the air conditioning does not exist - no hotkey, no sound."},
    {"Climate", "AcStartsOn", "Air on at start", nullptr,
     "Starts every session with the air conditioning on. The game has no air conditioning of its own: this is a control of the mod."},
    {"Climate", "FogHint", "Fog hint", nullptr,
     "The first time the glass fogs up in each session, shows the air conditioning's hotkey on screen for a few seconds."},
    {"Dirt", "Enabled", "Dirty glass", nullptr, "Road dust on the windshield, taken off with the washer and the wipers."},
    {"Dirt", "Insects", "Insects", nullptr, "Insects stick to the glass at speed; the washer and the wipers take them off."},
    {"Dirt", "Birds", "Bird droppings", nullptr, "Birds soil the glass, driving or parked. Three washings take it off."},
    {"Dirt", "SideWindows", "Dust on side windows", nullptr, "The door windows collect dust too."},
    {"Dirt", "CleanOnRefuel", "Wash at the pump", nullptr, "Refuelling while stopped washes the whole glass."},
    {"Dirt", "Tank", "Washer reservoir", nullptr, "The washer's water runs out after 40 presses. Refuelling fills it."},
    {"Dirt", "DirtRoad", "Dust on dirt roads", nullptr, "On dirt and gravel the glass gets dirty much faster."},
    {"Dirt", "AutoWipe", "Wipe with it", nullptr, "The washer runs the wipers for a few passes and stops them. Uses the game's wiper key (P)."},
    {"Dirt", "Sound", "Washer sound", nullptr, "The pump and the spray, heard when the washer is pressed."},
};

constexpr const char* kQualityLabelsEn[] = {"LOW", "MEDIUM", "HIGH", "ULTRA", "EXPERIMENTAL"};
constexpr const char* kRainSourceLabelsEn[] = {"GAME", "MANUAL"};
constexpr const char* kStrengthLabelsEn[] = {"SUBTLE", "MEDIUM", "STRONG"};
constexpr const char* kCrackLabelsEn[] = {"NO", "YES", "AUTOMATIC"};
constexpr const char* kPresetLabelsEn[] = {"AUTOMATIC", "CLEAR", "CLOUDY", "RAIN", "STORM", "CUSTOM"};
constexpr const char* kWiperSourceLabelsEn[] = {"GAME", "MANUAL", "OFF"};
constexpr const char* kWiperSpeedLabelsEn[] = {"INTERMITTENT", "SLOW", "FAST"};
constexpr const char* kGameDropsLabelsEn[] = {"HIDE", "KEEP"};
constexpr const char* kWaterLookLabelsEn[] = {"Newest", "Legacy"};
constexpr const char* kInjectionLabelsEn[] = {"AUTO", "BEFORE HUD", "AT THE END"};
constexpr const char* kDebugViewLabelsEn[] = {"None", "Drop height", "Film", "Micro droplets", "Mask", "Glass UV",
                                              "Depth", "Cover", "Game glass", "Contact", "Refraction", "Trail droplets",
                                              "Wiper pass", "Water sheet", "Refraction offset"};

struct EnumTextEn {
    const char* section;
    const char* key;
    const char* label;
    const char* tip;
    const char* const* labels;
};

constexpr EnumTextEn kEnumsEn[] = {
    {"Visual", "Quality", "Quality",
     "Number of drops and simulation resolution. Changing it restarts the water on the glass. Ultra and Experimental favour looks over "
     "performance (Experimental the most) and Experimental may be unstable; Low, Medium and High keep performance first.",
     kQualityLabelsEn},
    {"Visual", "WaterLook", "Water look",
     "Newest: the new water, with sharp-edged drops that light up with the lights of the scene. Legacy: the old water, each drop a small "
     "defocused lens. The switch is immediate and leaves the water already on the glass as it is.",
     kWaterLookLabelsEn},
    {"Weather", "RainSource", "Source",
     "Sets where the rain intensity comes from. Game follows the in-game weather automatically; Manual keeps the intensity set "
     "below, whatever the weather.", kRainSourceLabelsEn},
    {"Weather", "WeatherPreset", "Weather", "Weather requested from the game through console commands.", kPresetLabelsEn},
    {"Wipers", "Source", "Source",
     "Game: the wipers follow the in-game stalk. Manual: blades simulated by the mod run continuously at the chosen speed. "
     "Off: nothing clears the glass.", kWiperSourceLabelsEn},
    {"Wipers", "Speed", "Speed",
     "Blade speed for the Manual source. With the Game source it is only used when the stalk position cannot be read.",
     kWiperSpeedLabelsEn},
    {"Wipers", "ResidueSource", "Blade residue",
     "Where the blades' residue comes from. Game: it follows the damage of the truck's cabin, until the repair. Manual: the value below is "
     "used, whatever the truck's condition.", kRainSourceLabelsEn},
    {"Wipers", "BladeWearSource", "Blade wear",
     "Where the blades' wear comes from. Game: it follows the damage of the truck's cabin, until the repair. Manual: the value below is "
     "used, whatever the truck's condition.", kRainSourceLabelsEn},
    {"Glass", "GameDrops", "Game's drops",
     "Drops the game itself draws on the glass: hidden while the mod draws the water, or kept underneath.", kGameDropsLabelsEn},
    {"Advanced", "InjectionPoint", "Compositing",
     "When the water is added to the image. Auto: before the HUD, with the end as a fallback. Before HUD: only there. At the "
     "end: over everything, including the HUD and menus.", kInjectionLabelsEn},
    {"Debug", "View", "View", "Shows an internal layer of the simulation instead of the normal image.", kDebugViewLabelsEn},
    {"Dirt", "Strength", "Dirt strength", "How much the dust shows on the glass.", kStrengthLabelsEn},
    {"Dirt", "Crack", "Cracked glass", "Automatic: cracks on a knock until repaired. With TM True Realism, leave it on No.", kCrackLabelsEn},
};
// clang-format on

static_assert(std::size(kFloatsEn) == std::size(kFloats) && std::size(kBoolsEn) == std::size(kBools) && std::size(kEnumsEn) == std::size(kEnums),
              "one English text per descriptor");

bool Excluded(const char* section, const char* key) {
    return (!std::strcmp(section, "General") && (!std::strcmp(key, "Enabled") || !std::strcmp(key, "MenuHotkey"))) ||
           (!std::strcmp(section, "Weather") && !std::strcmp(key, "WeatherPreset"));
}

} // namespace

std::span<const FloatField> FloatFields() { return kFloats; }
std::span<const BoolField> BoolFields() { return kBools; }
std::span<const EnumField> EnumFields() { return kEnums; }
std::span<const OtherField> OtherFields() { return kOthers; }

const FloatField* FindField(float Config::*member) {
    for (const auto& f : kFloats)
        if (f.member == member) return &f;
    return nullptr;
}
const BoolField* FindField(bool Config::*member) {
    for (const auto& f : kBools)
        if (f.member == member) return &f;
    return nullptr;
}
const EnumField* FindEnum(const char* section, const char* key) {
    for (const auto& f : kEnums)
        if (!std::strcmp(f.section, section) && !std::strcmp(f.key, key)) return &f;
    return nullptr;
}

const Config& Defaults() {
    static const Config kDefaults{};
    return kDefaults;
}

bool IsChanged(const Config& c, const FloatField& f) { return std::fabs(c.*f.member - Defaults().*f.member) > f.step * 0.5f; }
bool IsChanged(const Config& c, const BoolField& f) { return c.*f.member != Defaults().*f.member; }
bool IsChanged(const Config& c, const EnumField& f) { return f.get(c) != f.get(Defaults()); }

int EnumIndex(const Config& c, const EnumField& f) {
    const int v = f.get(c);
    for (int i = 0; i < f.count; ++i)
        if (f.values[i] == v) return i;
    return 0;
}

namespace {
struct GraphicsRow {
    const char* section;
    const char* key;
    int tab;
};
// Where each GRAPHICS setting sits (the panel draws it there); every descriptor on kPageGraphics must be listed (unit test).
constexpr GraphicsRow kGraphicsRows[] = {
    {"Visual", "WaterLook", kGfxRain},        {"Visual", "Refraction", kGfxRain},      {"Visual", "Distortion", kGfxRain},
    {"Visual", "Reflection", kGfxRain},       {"Visual", "Specular", kGfxRain},        {"Visual", "LensBlur", kGfxRain},
    {"Visual", "WaterSmoothness", kGfxRain},  {"Visual", "EdgeSoftness", kGfxRain},    {"Visual", "NightGlare", kGfxRain},
    {"Visual", "FocusBlur", kGfxRain},        {"Visual", "VehicleSpray", kGfxRain},    {"Visual", "Quality", kGfxQuality},      {"Visual", "DynamicQuality", kGfxQuality},
    {"Visual", "GpuBudgetMs", kGfxQuality},   {"Advanced", "InjectionPoint", kGfxQuality},
    {"Glass", "SideWindows", kGfxWindows},    {"Glass", "OtherWindows", kGfxWindows},  {"Visual", "BusPassengerWindows", kGfxWindows},
    {"Glass", "UseGameGlass", kGfxWindows},   {"Glass", "GameDrops", kGfxWindows},     {"Glass", "CabinDepth", kGfxWindows},
};
} // namespace

int GraphicsTabOf(const char* section, const char* key) {
    for (const auto& r : kGraphicsRows)
        if (!std::strcmp(section, r.section) && !std::strcmp(key, r.key)) return r.tab;
    return -1;
}

int CountChangedOnGraphicsTab(const Config& c, int tab) {
    int n = 0;
    for (const auto& f : kFloats)
        if (f.page == kPageGraphics && GraphicsTabOf(f.section, f.key) == tab && IsChanged(c, f)) ++n;
    for (const auto& f : kBools)
        if (f.page == kPageGraphics && GraphicsTabOf(f.section, f.key) == tab && IsChanged(c, f)) ++n;
    for (const auto& f : kEnums)
        if (f.page == kPageGraphics && GraphicsTabOf(f.section, f.key) == tab && IsChanged(c, f)) ++n;
    return n;
}

int CountChangedOnPage(const Config& c, int page) {
    const Config& d = Defaults();
    int n = 0;
    for (const auto& f : kFloats)
        if (f.page == page && IsChanged(c, f)) ++n;
    for (const auto& f : kBools)
        if (f.page == page && !Excluded(f.section, f.key) && IsChanged(c, f)) ++n;
    for (const auto& f : kEnums)
        if (f.page == page && !Excluded(f.section, f.key) && IsChanged(c, f)) ++n;
    if (page == kPageSystem && !IEquals(c.logLevel, d.logLevel)) ++n;
    if (page == kPageWater && !IEquals(c.randomSeed, d.randomSeed)) ++n;
    if (page == kPageDiagnostics && c.debugSeed != d.debugSeed) ++n;
    return n;
}

void RestorePageDefaults(Config& c, int page) {
    const Config& d = Defaults();
    for (const auto& f : kFloats)
        if (f.page == page) c.*f.member = d.*f.member;
    for (const auto& f : kBools)
        if (f.page == page && !Excluded(f.section, f.key)) c.*f.member = d.*f.member;
    for (const auto& f : kEnums)
        if (f.page == page && !Excluded(f.section, f.key)) f.set(c, f.get(d));
    if (page == kPageSystem) c.logLevel = d.logLevel;
    if (page == kPageWater) c.randomSeed = d.randomSeed;
    if (page == kPageDiagnostics) c.debugSeed = d.debugSeed;
}

const char* LabelOf(const FloatField& f) { return Tr(f.label, kFloatsEn[&f - kFloats].label); }
const char* LabelIdleOf(const FloatField& f) { return Tr(f.labelIdle, kFloatsEn[&f - kFloats].labelIdle); }
const char* TipOf(const FloatField& f) { return Tr(f.tip, kFloatsEn[&f - kFloats].tip); }
const char* LabelOf(const BoolField& f) { return Tr(f.label, kBoolsEn[&f - kBools].label); }
const char* TipOf(const BoolField& f) { return Tr(f.tip, kBoolsEn[&f - kBools].tip); }
const char* LabelOf(const EnumField& f) { return Tr(f.label, kEnumsEn[&f - kEnums].label); }
const char* TipOf(const EnumField& f) { return Tr(f.tip, kEnumsEn[&f - kEnums].tip); }
const char* OptionOf(const EnumField& f, int index) {
    if (index < 0 || index >= f.count) return "";
    return Tr(f.labels[index], kEnumsEn[&f - kEnums].labels[index]);
}

bool EnglishTextsMatch() {
    for (size_t i = 0; i < std::size(kFloats); ++i)
        if (std::strcmp(kFloats[i].section, kFloatsEn[i].section) || std::strcmp(kFloats[i].key, kFloatsEn[i].key)) return false;
    for (size_t i = 0; i < std::size(kBools); ++i)
        if (std::strcmp(kBools[i].section, kBoolsEn[i].section) || std::strcmp(kBools[i].key, kBoolsEn[i].key)) return false;
    for (size_t i = 0; i < std::size(kEnums); ++i)
        if (std::strcmp(kEnums[i].section, kEnumsEn[i].section) || std::strcmp(kEnums[i].key, kEnumsEn[i].key)) return false;
    return true;
}

const char* DefaultTabId(int page) {
    static const char* const kIds[kDefaultTabCount] = {"rain", "look", "water", "wind", "wipers", "glass"};
    return page >= 0 && page < kDefaultTabCount ? kIds[page] : nullptr;
}

std::uint32_t DefaultTabsMask(const Config& c) {
    std::uint32_t mask = 0;
    std::string_view v = c.defaultTabs;
    while (!v.empty()) {
        const size_t comma = v.find(',');
        const std::string_view token = Trim(v.substr(0, comma));
        for (int p = 0; p < kDefaultTabCount; ++p)
            if (IEquals(token, DefaultTabId(p))) mask |= 1u << p;
        if (comma == std::string_view::npos) break;
        v.remove_prefix(comma + 1);
    }
    return mask;
}

void SetDefaultTabsMask(Config& c, std::uint32_t mask) {
    std::string s;
    for (int p = 0; p < kDefaultTabCount; ++p)
        if (mask & (1u << p)) {
            if (!s.empty()) s += ',';
            s += DefaultTabId(p);
        }
    c.defaultTabs = s;
}

void ApplyDefaultTabs(const Config& user, Config& out) {
    out = user;
    const std::uint32_t mask = DefaultTabsMask(user);
    for (int p = 0; p < kDefaultTabCount; ++p)
        if (mask & (1u << p)) RestorePageDefaults(out, p);
}

// --- The simple panel -------------------------------------------------------------------------------------------------

SimpleRain SimpleRainOf(const Config& c) {
    if (c.rainSource == RainSource::Manual) {
        if (c.intensity < kSimpleRainFrom) return SimpleRain::Dry;
        return c.intensity >= kSimpleStormFrom ? SimpleRain::Storm : SimpleRain::Rain;
    }
    if (c.controlGameWeather) {
        if (c.weatherPreset == WeatherPreset::Clear || c.weatherPreset == WeatherPreset::Cloudy) return SimpleRain::Dry;
        if (c.weatherPreset == WeatherPreset::Rain) return SimpleRain::Rain;
        if (c.weatherPreset == WeatherPreset::Storm) return SimpleRain::Storm;
    }
    return SimpleRain::Game;
}

WeatherPreset SimpleRainPreset(SimpleRain choice) {
    switch (choice) {
    case SimpleRain::Dry: return WeatherPreset::Clear;
    case SimpleRain::Rain: return WeatherPreset::Rain;
    case SimpleRain::Storm: return WeatherPreset::Storm;
    default: return WeatherPreset::Auto;
    }
}

WeatherPreset SetSimpleRain(Config& c, SimpleRain choice) {
    c.rainSimulation = true; // the water on the glass: its switch is not in the simple panel
    switch (choice) {
    case SimpleRain::Dry:
        c.rainSource = RainSource::Game;
        c.controlGameWeather = true;
        break;
    case SimpleRain::Rain:
        c.rainSource = RainSource::Manual;
        if (c.intensity < kSimpleRainFrom || c.intensity >= kSimpleStormFrom) c.intensity = 0.5f;
        c.controlGameWeather = true;
        break;
    case SimpleRain::Storm:
        c.rainSource = RainSource::Manual;
        if (c.intensity < kSimpleStormFrom) c.intensity = 1.0f;
        c.controlGameWeather = true;
        break;
    default:
        c.rainSource = RainSource::Game; // the game decides; the weather control stays as it was (Auto hands the weather back)
        break;
    }
    return SimpleRainPreset(choice);
}

namespace {

// What the simple panel shows (and so does not count as hidden).
bool SimpleShows(const char* section, const char* key) {
    static const char* const kShown[][2] = {{"Rain", "Intensity"},          {"Weather", "RainSource"}, {"Weather", "ControlGameWeather"},
                                            {"Rain", "DropDensity"},        {"Rain", "DropSize"},      {"Glass", "SideWindows"},
                                            {"Climate", "InteriorFog"},     {"Visual", "Quality"}};
    for (const auto& k : kShown)
        if (!std::strcmp(section, k[0]) && !std::strcmp(key, k[1])) return true;
    return false;
}

} // namespace

int CountHiddenChanges(const Config& c) {
    const Config& d = Defaults();
    int n = 0;
    for (const auto& f : kFloats)
        if (!SimpleShows(f.section, f.key) && IsChanged(c, f)) ++n;
    for (const auto& f : kBools)
        if (!SimpleShows(f.section, f.key) && !Excluded(f.section, f.key) && IsChanged(c, f)) ++n;
    for (const auto& f : kEnums)
        if (!SimpleShows(f.section, f.key) && !Excluded(f.section, f.key) && IsChanged(c, f)) ++n;
    if (c.quality == Quality::Experimental) ++n; // the simple panel offers Low to Ultra
    if (!IEquals(c.randomSeed, d.randomSeed)) ++n;
    if (!c.defaultTabs.empty()) ++n;
    return n;
}

void RestoreAllDefaults(Config& c) {
    for (int page = 0; page < kPageTabs; ++page) RestorePageDefaults(c, page);
    c.weatherPreset = WeatherPreset::Auto;
    c.defaultTabs.clear();
}

} // namespace rr::ui
