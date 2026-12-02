#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>

// FreeRTOS e Sistema ESP-IDF
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h" // Necessário para o Mutex
#include "esp_timer.h"

// Componentes de Rede e WebServer
#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "nvs.h" // [NVS] Leitura e gravação do menu
#include "esp_err.h"
#include "esp_http_server.h"

// Drivers dos Periféricos Locais
#include "st7735.h"
#include "a4988.h"

// ==========================================
// CONFIGURAÇÕES E PINOS
// ==========================================
#define PIN_BTN_ESQ     19
#define PIN_BTN_DIR     21
#define PIN_BALANCA     23

// VCC
// GND
#define PIN_DISP_CS     5 // 6
#define PIN_DISP_RST    4 // 5
#define PIN_DISP_DC     2 // 4 (A0)?
#define PIN_DISP_MOSI   22 // 3
#define PIN_DISP_SCK    18 // 2
// #define PIN_DISP_CS     32
// #define PIN_DISP_RST    33
// #define PIN_DISP_DC     14
// #define PIN_DISP_MOSI   22
// #define PIN_DISP_SCK    18
// LED

#define PIN_M1_STEP     26
#define PIN_M1_DIR      25
#define PIN_M1_EN       27

#define PIN_M2_STEP     14
// #define PIN_M2_STEP     4
#define PIN_M2_DIR      12 
#define PIN_M2_EN       13 

#define DEBOUNCE_MS     250
#define TIMEOUT_MOTOR   10000 // 10 segundos máximo para o motor girar

// ==========================================
// ESTRUTURAS DE DADOS
// ==========================================
typedef enum {
    ESTADO_ESCOLHER_PRODUTO,
    ESTADO_DISPENSANDO,
    ESTADO_LIBERANDO_RETIRADA,
    ESTADO_AGRADECER,
    ESTADO_ERRO_DISPENSA
} EstadoMaquina;

typedef enum {
    EVT_NENHUM,
    EVT_BOTAO_ESQ,
    EVT_BOTAO_DIR
} EventoBotao;

typedef struct {
    uint8_t id;
    char nome[20];            // Nome com tamanho fixo na struct para fácil cópia em RAM
    uint16_t preco_centavos;
    uint8_t estoque;
    uint8_t motor_id;         // Qual motor (1 ou 2) atua neste produto
} Produto;

typedef struct {
    Produto *produtos;        // Array dinâmico na RAM
    uint8_t total_produtos;
    uint8_t selecionado;
} Menu;

// ==========================================
// VARIÁVEIS GLOBAIS E SINCRONIZAÇÃO
// ==========================================
st7735_t display;
a4988_t motor_p1;
a4988_t motor_p2;

EstadoMaquina estado_atual = ESTADO_ESCOLHER_PRODUTO;
uint32_t tempo_estado_atual = 0;
bool atualizar_tela = true;

// Instância global do menu dinâmico
static Menu meu_menu = {
    .produtos = NULL,
    .total_produtos = 0,
    .selecionado = 0
};

// Mutex: Garante que a tarefa Web (HTTP) e a tarefa do Display não acessem a RAM juntas
SemaphoreHandle_t mutex_menu = NULL;

// ==========================================
// FUNÇÕES AUXILIARES DE MEMÓRIA E CRUD (RAM)
// ==========================================
uint32_t millis(void) {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

// ==========================================
// [NVS] PERSISTÊNCIA DO MENU NA FLASH
// ==========================================
// Chamar com o mutex já adquirido ou antes de iniciar o servidor Web.
// Formato do blob: 1 byte (quantidade) + vetor de Produto.
esp_err_t salvar_menu_nvs(Menu *m) {
    nvs_handle_t memoria;
    esp_err_t erro = nvs_open("vending", NVS_READWRITE, &memoria);
    if (erro != ESP_OK) {
        printf("Erro ao abrir NVS: %s\n", esp_err_to_name(erro));
        return erro;
    }

    size_t tamanho = 1 + m->total_produtos * sizeof(Produto);
    uint8_t *dados = malloc(tamanho);
    if (dados == NULL) {
        nvs_close(memoria);
        printf("Sem memoria para salvar menu\n");
        return ESP_ERR_NO_MEM;
    }

    dados[0] = m->total_produtos;
    if (m->total_produtos > 0) {
        memcpy(dados + 1, m->produtos, tamanho - 1);
    }

    erro = nvs_set_blob(memoria, "menu", dados, tamanho);
    if (erro == ESP_OK) {
        erro = nvs_commit(memoria);
    }

    free(dados);
    nvs_close(memoria);

    if (erro != ESP_OK) {
        printf("Erro ao salvar menu: %s\n", esp_err_to_name(erro));
    }
    return erro;
}

// Chamar durante a inicialização, antes de iniciar o servidor Web.
esp_err_t carregar_menu_nvs(Menu *m) {
    nvs_handle_t memoria;
    esp_err_t erro = nvs_open("vending", NVS_READONLY, &memoria);
    if (erro != ESP_OK) {
        return erro;
    }

    size_t tamanho = 0;
    erro = nvs_get_blob(memoria, "menu", NULL, &tamanho);
    if (erro != ESP_OK) {
        nvs_close(memoria);
        return erro;
    }

    if (tamanho < 1 || tamanho > 1 + 255 * sizeof(Produto)) {
        nvs_close(memoria);
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t *dados = malloc(tamanho);
    if (dados == NULL) {
        nvs_close(memoria);
        return ESP_ERR_NO_MEM;
    }

    erro = nvs_get_blob(memoria, "menu", dados, &tamanho);
    nvs_close(memoria);
    if (erro != ESP_OK) {
        free(dados);
        return erro;
    }
    
    if (tamanho < 1 || tamanho != 1 + dados[0] * sizeof(Produto)) {
        free(dados);
        return ESP_ERR_INVALID_SIZE;
    }

    Produto *produtos = NULL;
    if (dados[0] > 0) {
        produtos = malloc(tamanho - 1);
        if (produtos == NULL) {
            free(dados);
            return ESP_ERR_NO_MEM;
        }
        memcpy(produtos, dados + 1, tamanho - 1);
    }

    free(m->produtos);
    m->produtos = produtos;
    m->total_produtos = dados[0];
    m->selecionado = 0;
    free(dados);

    return ESP_OK;
}

void inicializar_menu_dinamico(Menu *m) {
    xSemaphoreTake(mutex_menu, portMAX_DELAY); // Tranca a porta (Bloqueia outros acessos)

    m->total_produtos = 3;
    // Reserva espaço na RAM para 3 structs Produto
    m->produtos = (Produto *)malloc(m->total_produtos * sizeof(Produto));
    ESP_ERROR_CHECK(m->produtos != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    Produto padrao[] = {
        {.id = 1, .nome = "Castanhas",  .preco_centavos = 700, .estoque = 5, .motor_id = 1},
        {.id = 2, .nome = "Chocolate",  .preco_centavos = 500, .estoque = 3, .motor_id = 2},
        {.id = 3, .nome = "Salgadinho", .preco_centavos = 420, .estoque = 0, .motor_id = 1},
    };
    memcpy(m->produtos, padrao, sizeof(padrao));
    m->selecionado = 0;

    xSemaphoreGive(mutex_menu); // Destranca a porta
}

// Adiciona um produto expandindo o tamanho do vetor na RAM via realloc
void adicionar_produto(Menu *m, const char *nome, uint16_t preco, uint8_t estoque, uint8_t motor_id) {
    xSemaphoreTake(mutex_menu, portMAX_DELAY);

    m->total_produtos++;
    // realloc: expande o bloco de memória atual mantendo o conteúdo anterior intacto
    m->produtos = (Produto *)realloc(m->produtos, m->total_produtos * sizeof(Produto));

    uint8_t idx = m->total_produtos - 1;
    m->produtos[idx].id = idx + 1;
    snprintf(m->produtos[idx].nome, sizeof(m->produtos[idx].nome), "%s", nome);
    m->produtos[idx].preco_centavos = preco;
    m->produtos[idx].estoque = estoque;
    m->produtos[idx].motor_id = motor_id;

    salvar_menu_nvs(m); // [NVS] Salva após adicionar
    atualizar_tela = true; // Força redesenhar o ST7735 para mostrar o novo produto
    xSemaphoreGive(mutex_menu);
}

// Remove um produto reorganizando o vetor e encolhendo o espaço via realloc
void remover_produto(Menu *m, uint8_t index) {
    xSemaphoreTake(mutex_menu, portMAX_DELAY);

    if (index >= m->total_produtos || m->total_produtos == 0) {
        xSemaphoreGive(mutex_menu);
        return;
    }

    // Desloca os itens posteriores para a esquerda sobrepondo o item excluído
    for (uint8_t i = index; i < m->total_produtos - 1; i++) {
        m->produtos[i] = m->produtos[i + 1];
    }

    m->total_produtos--;
    // Reduz o tamanho alocado na RAM
    m->produtos = (Produto *)realloc(m->produtos, m->total_produtos * sizeof(Produto));

    // Ajusta a seleção atual se o último item tiver sido apagado
    if (m->total_produtos == 0) {
        m->selecionado = 0;
    } else if (m->selecionado >= m->total_produtos) {
        m->selecionado = m->total_produtos - 1;
    }

    salvar_menu_nvs(m); // [NVS] Salva após remover
    atualizar_tela = true;
    xSemaphoreGive(mutex_menu);
}

// ==========================================
// FUNÇÕES DE INTERFACE (DISPLAY)
// ==========================================
void desenhar_rodape_botoes(st7735_t *dev, const char *txt_esq, const char *txt_dir) {
    uint16_t y_rodape = 140;
    st7735_fill_rect(dev, 0, y_rodape, 63, 20, COLOR_MOSS_GREEN);
    st7735_draw_string(dev, 4, y_rodape + 6, txt_esq, COLOR_CREAM);
    st7735_fill_rect(dev, 63, y_rodape, 2, 20, COLOR_SAGE_DARK);
    st7735_fill_rect(dev, 65, y_rodape, 63, 20, COLOR_ORANGE_WARM);
    st7735_draw_string(dev, 69, y_rodape + 6, txt_dir, COLOR_WHITE);
}

void desenhar_tela(st7735_t *dev, EstadoMaquina estado, Menu *m) {
    xSemaphoreTake(mutex_menu, portMAX_DELAY); // Garante leitura segura da RAM

    st7735_fill_screen(dev, COLOR_SAGE_DARK);

    if (estado == ESTADO_ESCOLHER_PRODUTO) {
        st7735_fill_rect(dev, 0, 0, 128, 20, COLOR_MOSS_GREEN);
        st7735_draw_string(dev, 10, 5, "SELECIONE:", COLOR_CREAM);

        uint16_t y_inicial = 35;
        // [ALTERADO] Usa m->total_produtos dinâmico em vez da constante antiga TOTAL_PRODUTOS
        for (uint8_t i = 0; i < m->total_produtos; i++) {
            uint16_t y = y_inicial + (i * 25);
            if (i == m->selecionado) {
                st7735_fill_rect(dev, 2, y - 3, 124, 18, COLOR_ORANGE_WARM);
                st7735_draw_string(dev, 5, y, ">", COLOR_AMBER);
                st7735_draw_string(dev, 15, y, m->produtos[i].nome, COLOR_WHITE);
            } else {
                st7735_draw_string(dev, 15, y, m->produtos[i].nome, COLOR_CREAM);
            }

            if (m->produtos[i].estoque == 0) {
                st7735_draw_string(dev, 95, y, "ESG", COLOR_RED);
            }
        }
        desenhar_rodape_botoes(dev, "MUDAR", "ENTRA");
    } 
    else if (estado == ESTADO_DISPENSANDO) {
        st7735_fill_rect(dev, 0, 0, 128, 20, COLOR_ORANGE_WARM);
        st7735_draw_string(dev, 10, 5, "PROCESSANDO", COLOR_WHITE);
        st7735_draw_string(dev, 10, 35, "Entregando...", COLOR_CREAM);
        st7735_draw_string(dev, 10, 55, m->produtos[m->selecionado].nome, COLOR_AMBER);
        
        // remover
        // xSemaphoreTake(mutex_menu, portMAX_DELAY);
        // meu_menu.produtos[meu_menu.selecionado].estoque--;
        // salvar_menu_nvs(&meu_menu);
        // xSemaphoreGive(mutex_menu);
    }
    else if (estado == ESTADO_LIBERANDO_RETIRADA) {
        st7735_fill_rect(dev, 0, 0, 128, 20, COLOR_GREEN);
        st7735_draw_string(dev, 10, 5, "PRONTINHO!", COLOR_WHITE);
        st7735_draw_string(dev, 10, 45, "Pode retirar", COLOR_CREAM);
        st7735_draw_string(dev, 10, 65, "seu produto.", COLOR_WHITE);
    }
    else if (estado == ESTADO_AGRADECER) {
        st7735_draw_string(dev, 20, 50, "MUITO", COLOR_WHITE);
        st7735_draw_string(dev, 20, 70, "OBRIGADO!", COLOR_AMBER);
    }
    else if (estado == ESTADO_ERRO_DISPENSA) {
        st7735_fill_rect(dev, 0, 0, 128, 20, COLOR_RED);
        st7735_draw_string(dev, 10, 5, "FALHA!", COLOR_WHITE);
        st7735_draw_string(dev, 10, 45, "Produto preso", COLOR_CREAM);
        st7735_draw_string(dev, 10, 65, "Consulte suporte.", COLOR_WHITE);
    }

    xSemaphoreGive(mutex_menu); // Libera o Mutex após o desenho
}

// ==========================================
// SERVIDOR WEB HTTP & PAINEL DE CONTROLE
// ==========================================
// Página HTML salva na Flash do ESP32 que é enviada ao celular/PC
// static const char *HTML_PAGE =
// "<!DOCTYPE html>\n"
// "<html lang=\"pt-BR\">\n"
// "<head>\n"
// "<meta charset=\"utf-8\">\n"
// "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
// "<meta name=\"theme-color\" content=\"#35483f\">\n"
// "<title>Vending Machine | Painel de controle</title>\n"
// "<style>\n"
// ":root{--sage:#35483f;--moss:#526b42;--orange:#e58a3c;--cream:#f5ebd7;--amber:#f4c45e;--red:#dc5252;--green:#55b56a;--white:#ffffff}\n"
// "*{box-sizing:border-box}body{margin:0;background:var(--sage);color:var(--cream);font:15px/1.5 Arial,sans-serif}button,input,select{font:inherit}button{cursor:pointer}button:focus-visible,input:focus-visible,select:focus-visible{outline:3px solid var(--amber);outline-offset:3px}\n"
// "header{background:var(--moss);border-bottom:3px solid var(--orange)}.top{max-width:1120px;margin:auto;padding:20px 24px;display:flex;align-items:center;justify-content:space-between;gap:14px}.brand{display:flex;align-items:center;gap:12px}.logo{width:42px;height:48px;border:2px solid var(--cream);border-radius:8px;display:grid;grid-template-columns:repeat(2,1fr);gap:4px;padding:7px;flex-shrink:0}.logo i{background:var(--cream);border-radius:2px}.logo i:last-child{background:var(--orange)}h1,h2,p{margin:0}h1{font-size:clamp(21px,4vw,28px);line-height:1.15}.eyebrow{font-size:11px;letter-spacing:1.6px;text-transform:uppercase;font-weight:bold;opacity:.85}.subtitle{font-size:13px;opacity:.86;margin-top:5px}.connection{font-size:12px;display:flex;align-items:center;gap:7px;white-space:nowrap}.dot{width:9px;height:9px;border-radius:50%;background:var(--amber)}.connection.online .dot{background:var(--green)}.connection.offline .dot{background:var(--red)}\n"
// "main{max-width:1120px;margin:auto;padding:28px 24px 40px}.intro{margin-bottom:20px}.intro h2{font-size:24px}.intro p{opacity:.82;margin-top:4px}.stats{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:12px;margin-bottom:24px}.stat{padding:16px 18px;background:rgba(255,255,255,.07);border:1px solid rgba(255,255,255,.16);border-radius:12px}.stat span{font-size:13px;display:block}.stat strong{display:block;font-size:30px;line-height:1.15;margin-top:6px;color:var(--cream)}.stat:last-child strong{color:var(--amber)}\n"
// ".layout{display:grid;grid-template-columns:minmax(250px,1fr) minmax(0,2fr);gap:20px;align-items:start}.panel{background:rgba(0,0,0,.14);border:1px solid rgba(255,255,255,.17);border-radius:12px;overflow:hidden}.panel-head{padding:17px 18px;background:var(--moss);display:flex;justify-content:space-between;align-items:center;gap:10px}.panel-head h2{font-size:17px}.panel-body{padding:18px}.field{display:grid;gap:5px;margin-bottom:14px}label{font-weight:bold;font-size:13px}input,select{width:100%;min-width:0;padding:11px 12px;background:var(--cream);color:#202c23;border:1px solid transparent;border-radius:7px;min-height:44px}input::placeholder{color:#687268}.fields{display:grid;grid-template-columns:1fr 1fr;gap:10px}.primary{background:var(--orange);color:#201b13;border:0;border-radius:7px;width:100%;min-height:44px;font-weight:bold;padding:12px}.primary:hover,.refresh:hover,.delete:hover{filter:brightness(1.1)}.hint{font-size:12px;opacity:.8;margin-top:12px}.refresh{background:transparent;border:1px solid var(--cream);color:var(--cream);border-radius:7px;padding:7px 10px;font-size:12px;min-height:36px}.table-wrap{overflow:auto}table{border-collapse:collapse;width:100%;text-align:left;font-size:14px}th{font-size:11px;text-transform:uppercase;letter-spacing:.5px;opacity:.8}th,td{padding:13px 10px;border-bottom:1px solid rgba(255,255,255,.12);vertical-align:middle}td:nth-child(2){overflow-wrap:anywhere;font-weight:bold}tbody tr:last-child td{border-bottom:0}.money{white-space:nowrap}.badge{display:inline-block;padding:4px 8px;border-radius:6px;font-size:12px;font-weight:bold;white-space:nowrap;background:var(--cream);color:#243e2a}.badge.low{background:var(--amber);color:#32230e}.badge.empty{background:var(--red);color:#201010}.delete{background:transparent;color:var(--cream);border:1px solid var(--red);border-radius:6px;padding:7px 10px;font-size:12px;min-height:34px}.delete:hover{background:var(--red);color:#201010}.message{padding:18px;text-align:center;opacity:.85}.list-footer{padding:12px 18px;border-top:1px solid rgba(255,255,255,.12);font-size:12px;opacity:.85}.legend{display:flex;flex-wrap:wrap;gap:7px 14px;padding:0 18px 15px;font-size:11px}.legend span{display:flex;align-items:center;gap:5px}.legend i{width:8px;height:8px;border-radius:50%;background:var(--cream)}.legend span:nth-child(2) i{background:var(--amber)}.legend span:nth-child(3) i{background:var(--red)}footer{max-width:1120px;margin:auto;padding:0 24px 24px;font-size:12px;opacity:.7;text-align:center}\n"
// "@media(max-width:900px){.layout{grid-template-columns:1fr}.form-grid{display:grid;grid-template-columns:1fr 1fr;gap:0 14px}.form-grid .fields{display:contents}.primary{grid-column:1/-1}.hint{grid-column:1/-1}}\n"
// "@media(max-width:600px){.top{padding:16px;align-items:flex-start}.connection{white-space:normal;max-width:95px;line-height:1.2;padding-top:6px}.logo{width:34px;height:40px;padding:5px}.brand{gap:9px}main{padding:20px 12px 28px}.intro h2{font-size:21px}.stats{gap:7px;margin-bottom:16px}.stat{padding:10px 8px}.stat span{font-size:11px;line-height:1.3}.stat strong{font-size:24px}.layout{gap:16px}.panel-head,.panel-body{padding:14px}.form-grid{grid-template-columns:1fr 1fr;gap:0 10px}.field:first-child{grid-column:1/-1}.form-grid>.field:last-of-type{grid-column:1/-1}.table-wrap{overflow:visible;padding:10px}.table-wrap table,.table-wrap tbody{display:block}.table-wrap thead{position:absolute;width:1px;height:1px;overflow:hidden;clip:rect(0,0,0,0)}.table-wrap tr{display:grid;grid-template-columns:1fr 1fr;gap:8px 12px;padding:12px;margin-bottom:9px;border:1px solid rgba(255,255,255,.16);border-radius:8px;background:rgba(255,255,255,.04)}.table-wrap tr:last-child{margin-bottom:0}.table-wrap td{display:block;border:0;padding:0;min-width:0}.table-wrap td::before{content:attr(data-label);display:block;font-size:10px;text-transform:uppercase;letter-spacing:.5px;font-weight:normal;opacity:.75;margin-bottom:3px}.table-wrap td:nth-child(2){grid-column:1/-1;grid-row:1;font-size:17px}.table-wrap td:nth-child(2)::before{display:none}.table-wrap td:last-child{display:flex;align-items:end;justify-content:flex-end}.table-wrap td:last-child::before{display:none}.delete{min-height:40px;padding:9px 13px}.legend{padding:0 14px 12px}}\n"
// "</style>\n"
// "<!-- PALETA_DISPLAY -->\n"
// "</head>\n"
// "<body>\n"
// "<header><div class=\"top\"><div class=\"brand\"><div class=\"logo\" aria-hidden=\"true\"><i></i><i></i><i></i><i></i></div><div><div class=\"eyebrow\">Painel administrativo</div><h1>Vending Machine</h1><p class=\"subtitle\">Controle de produtos e estoque</p></div></div><div class=\"connection\" id=\"connection\" role=\"status\"><span class=\"dot\"></span><span id=\"connection-text\">Conectando</span></div></div></header>\n"
// "<main><div class=\"intro\"><h2>Gerenciamento de estoque</h2><p>Cadastre e acompanhe os produtos da sua máquina.</p></div>\n"
// "<section class=\"stats\" aria-label=\"Resumo de estoque\"><div class=\"stat\"><span>Produtos cadastrados</span><strong id=\"total\">—</strong></div><div class=\"stat\"><span>Unidades em estoque</span><strong id=\"units\">—</strong></div><div class=\"stat\"><span>Produtos esgotados</span><strong id=\"soldout\">—</strong></div></section>\n"
// "<div class=\"layout\"><section class=\"panel\"><div class=\"panel-head\"><h2>Adicionar produto</h2></div><div class=\"panel-body\"><form action=\"/add\" method=\"GET\" class=\"form-grid\" id=\"add-form\"><div class=\"field\"><label for=\"nome\">Nome do produto</label><input id=\"nome\" name=\"nome\" placeholder=\"Ex.: Chocolate\" maxlength=\"19\" required></div><div class=\"fields\"><div class=\"field\"><label for=\"preco\">Preço (centavos)</label><input id=\"preco\" name=\"preco\" type=\"number\" min=\"0\" max=\"65535\" step=\"1\" placeholder=\"500\" required></div><div class=\"field\"><label for=\"estoque\">Estoque</label><input id=\"estoque\" name=\"estoque\" type=\"number\" min=\"0\" max=\"255\" step=\"1\" placeholder=\"5\" required></div></div><div class=\"field\"><label for=\"motor\">Motor associado</label><select id=\"motor\" name=\"motor\"><option value=\"1\">Motor 1</option><option value=\"2\">Motor 2</option></select></div><button class=\"primary\" type=\"submit\">+ Cadastrar produto</button><p class=\"hint\">Exemplo: 500 centavos equivalem a R$ 5,00.</p></form></div></section>\n"
// "<section class=\"panel\"><div class=\"panel-head\"><h2>Produtos cadastrados</h2><button class=\"refresh\" id=\"refresh\" type=\"button\">Atualizar</button></div><div id=\"list\" class=\"table-wrap\"><p class=\"message\">Carregando produtos...</p></div><div class=\"legend\"><span><i></i>Disponível</span><span><i></i>Estoque baixo (1–2)</span><span><i></i>Esgotado</span></div><div class=\"list-footer\" id=\"last-update\" role=\"status\">Aguardando atualização...</div></section></div></main>\n"
// "<footer>Vending Machine · ESP32 · Painel local</footer>\n"
// "<script>\n"
// "const el=id=>document.getElementById(id);\n"
// "const currency=new Intl.NumberFormat('pt-BR',{style:'currency',currency:'BRL'});\n"
// "let busy=false,timer=null,lastData=null;\n"
// "function cell(row,label,value){const td=row.insertCell();td.dataset.label=label;if(value instanceof Node)td.append(value);else td.textContent=value;return td;}\n"
// "function render(data){\n"
// "  el('total').textContent=data.length;\n"
// "  el('units').textContent=data.reduce((sum,p)=>sum+Number(p.estoque),0);\n"
// "  el('soldout').textContent=data.filter(p=>Number(p.estoque)===0).length;\n"
// "  if(!data.length){const p=document.createElement('p');p.className='message';p.textContent='Nenhum produto cadastrado.';el('list').replaceChildren(p);return;}\n"
// "  const table=document.createElement('table');const hr=table.createTHead().insertRow();\n"
// "  ['ID','Produto','Preço','Estoque','Motor','Ação'].forEach(s=>{const th=document.createElement('th');th.scope='col';th.textContent=s;hr.append(th);});\n"
// "  const body=table.createTBody();\n"
// "  data.forEach((p,i)=>{const row=body.insertRow();cell(row,'ID',p.id);cell(row,'Produto',p.nome);cell(row,'Preço',currency.format(p.preco/100)).className='money';\n"
// "    const stock=document.createElement('span');stock.className='badge'+(p.estoque===0?' empty':p.estoque<=2?' low':'');stock.textContent=p.estoque===0?'0 · Esgotado':p.estoque+' un.';cell(row,'Estoque',stock);cell(row,'Motor','M'+p.motor);\n"
// "    const btn=document.createElement('button');btn.type='button';btn.className='delete';btn.textContent='Excluir';btn.setAttribute('aria-label','Excluir '+p.nome);btn.addEventListener('click',()=>{if(confirm('Excluir '+p.nome+'?')) excluir(i);});cell(row,'Ação',btn);\n"
// "  });el('list').replaceChildren(table);\n"
// "}\n"
// "function excluir(i){location.href='/del?index='+i;}\n"
// "async function obterProdutos(){const r=await fetch('/api/produtos',{cache:'no-store'});if(!r.ok)throw Error('HTTP '+r.status);return r.json();}\n"
// "async function atualizar(){if(busy)return;clearTimeout(timer);busy=true;try{const data=await obterProdutos();if(!Array.isArray(data))throw Error('Resposta inválida');const key=JSON.stringify(data);if(key!==lastData){render(data);lastData=key;}el('connection').className='connection online';el('connection-text').textContent='Conectado';el('last-update').textContent='Atualizado às '+new Date().toLocaleTimeString('pt-BR')+' · Automático a cada 3 s';}catch(e){el('connection').className='connection offline';el('connection-text').textContent='Sem conexão';el('last-update').textContent='Falha na atualização. Tentando novamente...';if(lastData===null){const p=document.createElement('p');p.className='message';p.textContent='Não foi possível carregar os produtos.';el('list').replaceChildren(p);}}finally{busy=false;timer=setTimeout(atualizar,3000);}}\n"
// "el('refresh').addEventListener('click',atualizar);\n"
// "atualizar();\n"
// "</script>\n"
// "</body>\n"
// "</html>\n";
static const char *HTML_PAGE =
"<!DOCTYPE html>\n"
"<html lang=\"pt-BR\">\n"
"<head>\n"
"<meta charset=\"utf-8\">\n"
"<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
"<meta name=\"theme-color\" content=\"#35483f\">\n"
"<title>Vending Machine | Painel de controle</title>\n"
"<style>\n"
":root{--sage:#35483f;--moss:#526b42;--orange:#e58a3c;--cream:#f5ebd7;--amber:#f4c45e;--red:#dc5252;--green:#55b56a;--white:#ffffff}\n"
"*{box-sizing:border-box}body{margin:0;background:var(--sage);color:var(--cream);font:15px/1.5 Arial,sans-serif}button,input,select{font:inherit}button{cursor:pointer}button:focus-visible,input:focus-visible,select:focus-visible{outline:3px solid var(--amber);outline-offset:3px}\n"
"header{background:var(--moss);border-bottom:3px solid var(--orange)}.top{max-width:1120px;margin:auto;padding:20px 24px;display:flex;align-items:center;justify-content:space-between;gap:14px}.brand{display:flex;align-items:center;gap:12px}.logo{width:42px;height:48px;border:2px solid var(--cream);border-radius:8px;display:grid;grid-template-columns:repeat(2,1fr);gap:4px;padding:7px;flex-shrink:0}.logo i{background:var(--cream);border-radius:2px}.logo i:last-child{background:var(--orange)}h1,h2,p{margin:0}h1{font-size:clamp(21px,4vw,28px);line-height:1.15}.eyebrow{font-size:11px;letter-spacing:1.6px;text-transform:uppercase;font-weight:bold;opacity:.85}.subtitle{font-size:13px;opacity:.86;margin-top:5px}.connection{font-size:12px;display:flex;align-items:center;gap:7px;white-space:nowrap}.dot{width:9px;height:9px;border-radius:50%;background:var(--amber)}.connection.online .dot{background:var(--green)}.connection.offline .dot{background:var(--red)}\n"
"main{max-width:1120px;margin:auto;padding:28px 24px 40px}.intro{margin-bottom:20px}.intro h2{font-size:24px}.intro p{opacity:.82;margin-top:4px}.stats{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:12px;margin-bottom:24px}.stat{padding:16px 18px;background:rgba(255,255,255,.07);border:1px solid rgba(255,255,255,.16);border-radius:12px}.stat span{font-size:13px;display:block}.stat strong{display:block;font-size:30px;line-height:1.15;margin-top:6px;color:var(--cream)}.stat:last-child strong{color:var(--amber)}\n"
".layout{display:grid;grid-template-columns:minmax(250px,1fr) minmax(0,2fr);gap:20px;align-items:start}.panel{background:rgba(0,0,0,.14);border:1px solid rgba(255,255,255,.17);border-radius:12px;overflow:hidden}.panel-head{padding:17px 18px;background:var(--moss);display:flex;justify-content:space-between;align-items:center;gap:10px}.panel-head h2{font-size:17px}.panel-body{padding:18px}.field{display:grid;gap:5px;margin-bottom:14px}label{font-weight:bold;font-size:13px}input,select{width:100%;min-width:0;padding:11px 12px;background:var(--cream);color:#202c23;border:1px solid transparent;border-radius:7px;min-height:44px}input::placeholder{color:#687268}.fields{display:grid;grid-template-columns:1fr 1fr;gap:10px}.primary{background:var(--orange);color:#201b13;border:0;border-radius:7px;width:100%;min-height:44px;font-weight:bold;padding:12px}.primary:hover,.refresh:hover,.delete:hover{filter:brightness(1.1)}.hint{font-size:12px;opacity:.8;margin-top:12px}.refresh{background:transparent;border:1px solid var(--cream);color:var(--cream);border-radius:7px;padding:7px 10px;font-size:12px;min-height:36px}.table-wrap{overflow:auto}table{border-collapse:collapse;width:100%;text-align:left;font-size:14px}th{font-size:11px;text-transform:uppercase;letter-spacing:.5px;opacity:.8}th,td{padding:13px 10px;border-bottom:1px solid rgba(255,255,255,.12);vertical-align:middle}td:nth-child(2){overflow-wrap:anywhere;font-weight:bold}tbody tr:last-child td{border-bottom:0}.money{white-space:nowrap}.badge{display:inline-block;padding:4px 8px;border-radius:6px;font-size:12px;font-weight:bold;white-space:nowrap;background:var(--cream);color:#243e2a}.badge.low{background:var(--amber);color:#32230e}.badge.empty{background:var(--red);color:#201010}.delete{background:transparent;color:var(--cream);border:1px solid var(--red);border-radius:6px;padding:7px 10px;font-size:12px;min-height:34px}.delete:hover{background:var(--red);color:#201010}.message{padding:18px;text-align:center;opacity:.85}.list-footer{padding:12px 18px;border-top:1px solid rgba(255,255,255,.12);font-size:12px;opacity:.85}.legend{display:flex;flex-wrap:wrap;gap:7px 14px;padding:0 18px 15px;font-size:11px}.legend span{display:flex;align-items:center;gap:5px}.legend i{width:8px;height:8px;border-radius:50%;background:var(--cream)}.legend span:nth-child(2) i{background:var(--amber)}.legend span:nth-child(3) i{background:var(--red)}footer{max-width:1120px;margin:auto;padding:0 24px 24px;font-size:12px;opacity:.7;text-align:center}\n"
"@media(max-width:900px){.layout{grid-template-columns:1fr}.form-grid{display:grid;grid-template-columns:1fr 1fr;gap:0 14px}.form-grid .fields{display:contents}.primary{grid-column:1/-1}.hint{grid-column:1/-1}}\n"
"@media(max-width:600px){.top{padding:16px;align-items:flex-start}.connection{white-space:normal;max-width:95px;line-height:1.2;padding-top:6px}.logo{width:34px;height:40px;padding:5px}.brand{gap:9px}main{padding:20px 12px 28px}.intro h2{font-size:21px}.stats{gap:7px;margin-bottom:16px}.stat{padding:10px 8px}.stat span{font-size:11px;line-height:1.3}.stat strong{font-size:24px}.layout{gap:16px}.panel-head,.panel-body{padding:14px}.form-grid{grid-template-columns:1fr 1fr;gap:0 10px}.field:first-child{grid-column:1/-1}.form-grid>.field:last-of-type{grid-column:1/-1}.table-wrap{overflow:visible;padding:10px}.table-wrap table,.table-wrap tbody{display:block}.table-wrap thead{position:absolute;width:1px;height:1px;overflow:hidden;clip:rect(0,0,0,0)}.table-wrap tr{display:grid;grid-template-columns:1fr 1fr;gap:8px 12px;padding:12px;margin-bottom:9px;border:1px solid rgba(255,255,255,.16);border-radius:8px;background:rgba(255,255,255,.04)}.table-wrap tr:last-child{margin-bottom:0}.table-wrap td{display:block;border:0;padding:0;min-width:0}.table-wrap td::before{content:attr(data-label);display:block;font-size:10px;text-transform:uppercase;letter-spacing:.5px;font-weight:normal;opacity:.75;margin-bottom:3px}.table-wrap td:nth-child(2){grid-column:1/-1;grid-row:1;font-size:17px}.table-wrap td:nth-child(2)::before{display:none}.table-wrap td:last-child{display:flex;align-items:end;justify-content:flex-end}.table-wrap td:last-child::before{display:none}.delete{min-height:40px;padding:9px 13px}.legend{padding:0 14px 12px}}\n"
"</style>\n"
"</head>\n"
"<body>\n"
"<header><div class=\"top\"><div class=\"brand\"><div class=\"logo\" aria-hidden=\"true\"><i></i><i></i><i></i><i></i></div><div><div class=\"eyebrow\">Painel administrativo</div><h1>Vending Machine</h1><p class=\"subtitle\">Controle de produtos e estoque</p></div></div><div class=\"connection\" id=\"connection\" role=\"status\"><span class=\"dot\"></span><span id=\"connection-text\">Conectando</span></div></div></header>\n"
"<main><div class=\"intro\"><h2>Gerenciamento de estoque</h2><p>Cadastre e acompanhe os produtos da sua máquina.</p></div>\n"
"<section class=\"stats\" aria-label=\"Resumo de estoque\"><div class=\"stat\"><span>Produtos cadastrados</span><strong id=\"total\">—</strong></div><div class=\"stat\"><span>Unidades em estoque</span><strong id=\"units\">—</strong></div><div class=\"stat\"><span>Produtos esgotados</span><strong id=\"soldout\">—</strong></div></section>\n"
"<div class=\"layout\"><section class=\"panel\"><div class=\"panel-head\"><h2>Adicionar produto</h2></div><div class=\"panel-body\"><form action=\"/add\" method=\"GET\" class=\"form-grid\" id=\"add-form\"><div class=\"field\"><label for=\"nome\">Nome do produto</label><input id=\"nome\" name=\"nome\" placeholder=\"Ex.: Chocolate\" maxlength=\"19\" required></div><div class=\"fields\"><div class=\"field\"><label for=\"preco\">Preço (centavos)</label><input id=\"preco\" name=\"preco\" type=\"number\" min=\"0\" max=\"65535\" step=\"1\" placeholder=\"500\" required></div><div class=\"field\"><label for=\"estoque\">Estoque</label><input id=\"estoque\" name=\"estoque\" type=\"number\" min=\"0\" max=\"255\" step=\"1\" placeholder=\"5\" required></div></div><div class=\"field\"><label for=\"motor\">Motor associado</label><select id=\"motor\" name=\"motor\"><option value=\"1\">Motor 1</option><option value=\"2\">Motor 2</option></select></div><button class=\"primary\" type=\"submit\">+ Cadastrar produto</button><p class=\"hint\">Exemplo: 500 centavos equivalem a R$ 5,00.</p></form></div></section>\n"
"<section class=\"panel\"><div class=\"panel-head\"><h2>Produtos cadastrados</h2><button class=\"refresh\" id=\"refresh\" type=\"button\">Atualizar</button></div><div id=\"list\" class=\"table-wrap\"><p class=\"message\">Carregando produtos...</p></div><div class=\"legend\"><span><i></i>Disponível</span><span><i></i>Estoque baixo (1–2)</span><span><i></i>Esgotado</span></div><div class=\"list-footer\" id=\"last-update\" role=\"status\">Aguardando atualização...</div></section></div></main>\n"
"<footer>Vending Machine · ESP32 · Painel local</footer>\n"
"<script>\n"
"const el=id=>document.getElementById(id);\n"
"const currency=new Intl.NumberFormat('pt-BR',{style:'currency',currency:'BRL'});\n"
"let busy=false,timer=null,lastData=null;\n"
"function cell(row,label,value){const td=row.insertCell();td.dataset.label=label;if(value instanceof Node)td.append(value);else td.textContent=value;return td;}\n"
"function render(data){\n"
"  el('total').textContent=data.length;\n"
"  el('units').textContent=data.reduce((sum,p)=>sum+Number(p.estoque),0);\n"
"  el('soldout').textContent=data.filter(p=>Number(p.estoque)===0).length;\n"
"  if(!data.length){const p=document.createElement('p');p.className='message';p.textContent='Nenhum produto cadastrado.';el('list').replaceChildren(p);return;}\n"
"  const table=document.createElement('table');const hr=table.createTHead().insertRow();\n"
"  ['ID','Produto','Preço','Estoque','Motor','Ação'].forEach(s=>{const th=document.createElement('th');th.scope='col';th.textContent=s;hr.append(th);});\n"
"  const body=table.createTBody();\n"
"  data.forEach((p,i)=>{const row=body.insertRow();cell(row,'ID',p.id);cell(row,'Produto',p.nome);cell(row,'Preço',currency.format(p.preco/100)).className='money';\n"
"    const stock=document.createElement('span');stock.className='badge'+(p.estoque===0?' empty':p.estoque<=2?' low':'');stock.textContent=p.estoque===0?'0 · Esgotado':p.estoque+' un.';cell(row,'Estoque',stock);cell(row,'Motor','M'+p.motor);\n"
"    const btn=document.createElement('button');btn.type='button';btn.className='delete';btn.textContent='Excluir';btn.setAttribute('aria-label','Excluir '+p.nome);btn.addEventListener('click',()=>{if(confirm('Excluir '+p.nome+'?')) excluir(i);});cell(row,'Ação',btn);\n"
"  });el('list').replaceChildren(table);\n"
"}\n"
"function excluir(i){location.href='/del?index='+i;}\n"
"async function obterProdutos(){const r=await fetch('/api/produtos',{cache:'no-store'});if(!r.ok)throw Error('HTTP '+r.status);return r.json();}\n"
"async function atualizar(){if(busy)return;clearTimeout(timer);busy=true;try{const data=await obterProdutos();if(!Array.isArray(data))throw Error('Resposta inválida');const key=JSON.stringify(data);if(key!==lastData){render(data);lastData=key;}el('connection').className='connection online';el('connection-text').textContent='Conectado';el('last-update').textContent='Atualizado às '+new Date().toLocaleTimeString('pt-BR')+' · Automático a cada 3 s';}catch(e){el('connection').className='connection offline';el('connection-text').textContent='Sem conexão';el('last-update').textContent='Falha na atualização. Tentando novamente...';if(lastData===null){const p=document.createElement('p');p.className='message';p.textContent='Não foi possível carregar os produtos.';el('list').replaceChildren(p);}}finally{busy=false;timer=setTimeout(atualizar,3000);}}\n"
"el('refresh').addEventListener('click',atualizar);\n"
"atualizar();\n"
"</script>\n"
"</body>\n"
"</html>\n";



// GET / -> Serve a página Web
esp_err_t get_root_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, HTML_PAGE, HTTPD_RESP_USE_STRLEN);
}

// GET /api/produtos -> Retorna a lista da RAM como JSON para o JavaScript
esp_err_t get_produtos_json_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");

    xSemaphoreTake(mutex_menu, portMAX_DELAY);
    char buf[512] = "[";
    for (uint8_t i = 0; i < meu_menu.total_produtos; i++) {
        char p[128];
        snprintf(p, sizeof(p), "{\"id\":%d,\"nome\":\"%s\",\"preco\":%d,\"estoque\":%d,\"motor\":%d}%s",
                 meu_menu.produtos[i].id, meu_menu.produtos[i].nome,
                 meu_menu.produtos[i].preco_centavos, meu_menu.produtos[i].estoque,
                 meu_menu.produtos[i].motor_id, (i < meu_menu.total_produtos - 1) ? "," : "");
        strcat(buf, p);
    }
    strcat(buf, "]");
    xSemaphoreGive(mutex_menu);

    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

// GET /add?nome=X&preco=Y&estoque=Z&motor=W -> Recebe o formulário e adiciona o item
esp_err_t get_add_handler(httpd_req_t *req) {
    char query[128];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char nome[20] = {0}, preco_str[10] = {0}, est_str[10] = {0}, mot_str[10] = {0};

        httpd_query_key_value(query, "nome", nome, sizeof(nome));
        httpd_query_key_value(query, "preco", preco_str, sizeof(preco_str));
        httpd_query_key_value(query, "estoque", est_str, sizeof(est_str));
        httpd_query_key_value(query, "motor", mot_str, sizeof(mot_str));

        adicionar_produto(&meu_menu, nome, atoi(preco_str), atoi(est_str), atoi(mot_str));
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

// GET /del?index=N -> Recebe o índice do produto e apaga da RAM
esp_err_t get_del_handler(httpd_req_t *req) {
    char query[64];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char idx_str[10] = {0};
        httpd_query_key_value(query, "index", idx_str, sizeof(idx_str));
        remover_produto(&meu_menu, atoi(idx_str));
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

// Configura e inicializa o Ponto de Acesso (SoftAP Wi-Fi)
void wifi_init_softap(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t wifi_config = {
        .ap = {
            .ssid = "Vending-Config",
            .ssid_len = strlen("Vending-Config"),
            .channel = 1,
            .password = "",
            .max_connection = 4,
            .authmode = WIFI_AUTH_OPEN
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
}

// Registra os endpoints no Servidor Web
void start_webserver(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    httpd_handle_t server = NULL;

    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t uri_root = {.uri = "/", .method = HTTP_GET, .handler = get_root_handler};
        httpd_uri_t uri_json = {.uri = "/api/produtos", .method = HTTP_GET, .handler = get_produtos_json_handler};
        httpd_uri_t uri_add  = {.uri = "/add", .method = HTTP_GET, .handler = get_add_handler};
        httpd_uri_t uri_del  = {.uri = "/del", .method = HTTP_GET, .handler = get_del_handler};

        httpd_register_uri_handler(server, &uri_root);
        httpd_register_uri_handler(server, &uri_json);
        httpd_register_uri_handler(server, &uri_add);
        httpd_register_uri_handler(server, &uri_del);
    }
}

// ==========================================
// LEITURA DE BOTÕES
// ==========================================
EventoBotao ler_botoes() {
    static uint32_t ultimo_debounce_esq = 0;
    static uint32_t ultimo_debounce_dir = 0;
    uint32_t agora = millis();

    if (gpio_get_level(PIN_BTN_ESQ) == 0 && (agora - ultimo_debounce_esq > DEBOUNCE_MS)) {
        ultimo_debounce_esq = agora;
        return EVT_BOTAO_ESQ;
    }
    if (gpio_get_level(PIN_BTN_DIR) == 0 && (agora - ultimo_debounce_dir > DEBOUNCE_MS)) {
        ultimo_debounce_dir = agora;
        return EVT_BOTAO_DIR;
    }
    return EVT_NENHUM;
}

// ==========================================
// FUNÇÃO PRINCIPAL (Super Loop)
// ==========================================
void app_main(void) {
    // 1. Inicializa subsistema Flash NVS (Wi-Fi e menu)
    // [NVS] Não apaga a partição automaticamente em caso de erro.
    ESP_ERROR_CHECK(nvs_flash_init());

    // 2. Cria o Mutex de proteção de dados
    mutex_menu = xSemaphoreCreateMutex();

    // 3. [NVS] Recupera o menu salvo ou cria o menu padrão
    esp_err_t ret = carregar_menu_nvs(&meu_menu);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        inicializar_menu_dinamico(&meu_menu);
        ESP_ERROR_CHECK(salvar_menu_nvs(&meu_menu));
    } else {
        ESP_ERROR_CHECK(ret);
    }

    // 4. Configuração de Hardware dos Pinos
    gpio_set_direction(PIN_BTN_DIR, GPIO_MODE_INPUT);
    gpio_set_direction(PIN_BTN_ESQ, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PIN_BTN_DIR, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_BTN_ESQ, GPIO_PULLUP_ONLY);

    gpio_set_direction(PIN_BALANCA, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PIN_BALANCA, GPIO_PULLUP_ONLY);

    st7735_init(&display, SPI2_HOST, PIN_DISP_SCK, PIN_DISP_MOSI, PIN_DISP_CS, PIN_DISP_DC, PIN_DISP_RST);
    a4988_init(&motor_p1, PIN_M1_STEP, PIN_M1_DIR, PIN_M1_EN, 15000);
    a4988_init(&motor_p2, PIN_M2_STEP, PIN_M2_DIR, PIN_M2_EN, 15000);

    // 5. [NOVO] Inicia o Wi-Fi e o Servidor Web
    wifi_init_softap();
    start_webserver();

    // Splash inicial
    st7735_fill_screen(&display, COLOR_BLACK);
    st7735_draw_string(&display, 10, 30, "Iniciando...", COLOR_WHITE);
    vTaskDelay(pdMS_TO_TICKS(2000));

    // 6. Loop Principal (Máquina de Estados Não-Bloqueante)
    while (1) {
        uint32_t agora = millis();
        EventoBotao evt = ler_botoes();
        
        if (atualizar_tela) {
            desenhar_tela(&display, estado_atual, &meu_menu);
            atualizar_tela = false; 
        }

        switch (estado_atual) {
            case ESTADO_ESCOLHER_PRODUTO:
                if (evt == EVT_BOTAO_ESQ) {
                    xSemaphoreTake(mutex_menu, portMAX_DELAY);
                    if (meu_menu.total_produtos > 0) {
                        // Navegação circular dinâmica baseada em total_produtos
                        meu_menu.selecionado = (meu_menu.selecionado + 1) % meu_menu.total_produtos;
                    }
                    xSemaphoreGive(mutex_menu);
                    atualizar_tela = true;
                } 
                else if (evt == EVT_BOTAO_DIR) {
                    xSemaphoreTake(mutex_menu, portMAX_DELAY);
                    if (meu_menu.total_produtos > 0 && meu_menu.produtos[meu_menu.selecionado].estoque > 0) {
                        estado_atual = ESTADO_DISPENSANDO;
                        tempo_estado_atual = agora;
                        atualizar_tela = true;
                    }
                    xSemaphoreGive(mutex_menu);
                }
                break;

            case ESTADO_DISPENSANDO:
                // Seleção do motor baseada dinamicamente no motor_id do produto
                xSemaphoreTake(mutex_menu, portMAX_DELAY);
                uint8_t motor_id = meu_menu.produtos[meu_menu.selecionado].motor_id;
                xSemaphoreGive(mutex_menu);

                if (motor_id == 1) {
                    a4988_step(&motor_p1, 3, A4988_DIR_HOR);
                } else {
                    a4988_step(&motor_p2, 3, A4988_DIR_HOR);
                }

                // Condição de Sucesso: Produto caiu na balança
                if (gpio_get_level(PIN_BALANCA) == 0) {
                    a4988_disable(&motor_p1);
                    a4988_disable(&motor_p2);

                    xSemaphoreTake(mutex_menu, portMAX_DELAY);
                    meu_menu.produtos[meu_menu.selecionado].estoque--;
                    salvar_menu_nvs(&meu_menu); // [NVS] Salva o estoque atualizado
                    xSemaphoreGive(mutex_menu);

                    estado_atual = ESTADO_LIBERANDO_RETIRADA;
                    tempo_estado_atual = agora;
                    atualizar_tela = true;
                }
                // Condição de Falha: Timeout
                else if (agora - tempo_estado_atual > TIMEOUT_MOTOR) {
                    a4988_disable(&motor_p1);
                    a4988_disable(&motor_p2);
                    estado_atual = ESTADO_ERRO_DISPENSA;
                    tempo_estado_atual = agora;
                    atualizar_tela = true;
                }
                break;

            case ESTADO_LIBERANDO_RETIRADA:
                if (agora - tempo_estado_atual > 4000) {
                    estado_atual = ESTADO_AGRADECER;
                    tempo_estado_atual = agora;
                    atualizar_tela = true;
                }
                break;

            case ESTADO_AGRADECER:
                if (agora - tempo_estado_atual > 3000) {
                    estado_atual = ESTADO_ESCOLHER_PRODUTO;
                    atualizar_tela = true;
                }
                break;

            case ESTADO_ERRO_DISPENSA:
                if (agora - tempo_estado_atual > 4000) {
                    estado_atual = ESTADO_ESCOLHER_PRODUTO;
                    atualizar_tela = true;
                }
                break;
        }

        vTaskDelay(pdMS_TO_TICKS(10)); 
    }
}