# Cemu Remote GamePad — especificação para o cliente

> Nota para quem compila o emulador: o servidor usa Boost.Asio. O fork declara a dependência `boost-asio` no `vcpkg.json`; reexecute o CMake após aplicar o overlay para que o vcpkg instale os headers. O cliente remoto não precisa usar Boost ou Asio: basta implementar os contratos de rede descritos abaixo.

Este documento descreve o protocolo implementado no lado do emulador. O cliente pode ser feito como aplicativo nativo para Android, iOS ou desktop, sem criar um controle virtual no sistema operacional. Um cliente somente Web exigiria uma ponte de rede adicional para UDP.

## 1. Visão geral

O Cemu expõe três canais na rede local:

| Canal | Transporte | Direção | Uso |
|---|---|---|---|
| Pareamento | HTTP/TCP | Cliente → Cemu | PIN de seis dígitos e obtenção do token da sessão |
| Vídeo/áudio DRC | HTTP/TCP, multipart | Cemu → Cliente | Access units H.264 (Annex B) e PCM16 estéreo da saída de áudio do GamePad |
| Entrada/microfone/rumble | UDP | Bidirecional | Botões, eixos, toque, sensores, microfone e vibração |
| Câmera | HTTP/TCP POST | Cliente → Cemu | Quadro RGB888 cru de 640×480 da câmera do dispositivo |

O servidor escuta em IPv4 em todas as interfaces. A porta HTTP padrão é `26760` e a porta UDP padrão é `26761`. Se uma porta estiver ocupada, o Cemu escolhe uma porta livre. Portanto, use sempre as portas mostradas na janela do Cemu e/ou devolvidas pela resposta de pareamento; não as fixe no cliente.

O serviço aceita vários dispositivos pareados, mas somente um pode manter a sessão de entrada/vídeo ativa por vez. Cada instalação do app deve gerar um `device_id` estável (UUID), guardar o token recebido e reutilizá-los para reconectar. O token é a credencial do dispositivo; ele não depende do endereço IP, que pode mudar por DHCP.

## 2. Pareamento

1. No Cemu, abra **Options → Remote GamePad (LAN)**.
2. O Cemu inicia o servidor e mostra um QR Code e somente o IP, a porta TCP e o PIN. O QR contém um URI `cemu-remote://pair?host=...&port=...&pin=...`.
3. O cliente gera ou recupera o seu `device_id` persistente e faz um `GET` para `/pair`, por exemplo:

```http
GET /pair?pin=123456&device_id=3c2f8d48-7b7a-44a7-aed4-4ce9900f18d7&name=Pixel%208 HTTP/1.1
Host: 192.168.1.10:26760
```

Uma resposta válida é `200 OK` com JSON semelhante a:

```json
{
  "return_code": 4,
  "status": "paired",
  "message": "GamePad paired successfully",
  "protocol": "cemu-remote-gamepad-v1",
  "server_id": "<32 caracteres hexadecimais>",
  "token": "<32 caracteres hexadecimais>",
  "udp_port": 26761,
  "video_path": "/stream",
  "camera_path": "/camera-rgb",
  "audio_packet_magic": "CMIC",
  "video_format": "H264",
  "video_codec": "avc1"
}
```

O parâmetro `name` deve conter o nome/modelo do dispositivo em UTF-8 codificado como componente de URL (percent-encoding). O Cemu exibe esse nome em **Options → Manage paired GamePads**. O endpoint `/resume` também aceita `name` e atualiza o nome salvo sem exigir um novo pareamento. Se o nome estiver ausente, o Cemu usa `Android GamePad`.

O campo `server_id` identifica de forma persistente esta instalação do Cemu. Ele é um identificador aleatório de 128 bits, criado uma vez e salvo na configuração do emulador; permanece igual entre reinicializações e mudanças de IP/porta. O app deve usá-lo para impedir cadastros duplicados do mesmo PC. O mesmo valor é incluído nas respostas bem-sucedidas de `/pair` e `/resume`.

O token tem 128 bits aleatórios, codificados em 32 caracteres hexadecimais. Guarde-o de forma persistente junto ao `device_id` e envie-o em todos os pedidos autenticados e pacotes UDP. Para reconectar sem pedir o PIN novamente, use `GET /resume?device_id=<DEVICE_ID>&token=<TOKEN>&name=<DEVICE_MODEL>`. O endpoint `/resume` devolve o mesmo JSON de sessão do pareamento. Um novo `device_id` exige o PIN; o mesmo ID recebe o token que já estava salvo no Cemu.

Erros e resultados da API são sempre identificados por `return_code`, `status` e `message` no JSON. Não use o texto de `message` para decidir o fluxo; use o código numérico descrito na seção **9. Códigos de retorno**.

- `400 Bad Request`, código `3`: identidade do dispositivo ausente ou inválida.
- `403 Forbidden`, código `2`: PIN incorreto no endpoint `/pair`.
- `403 Forbidden`, código `1`: o dispositivo não está pareado no endpoint `/resume`.
- `409 Conflict`, código `0`: outro GamePad já está conectado e ocupa a sessão exclusiva de controle/vídeo.

Os dispositivos pareados permanecem salvos na configuração do Cemu mesmo após fechar o emulador. O serviço LAN também restaura o estado habilitado ao iniciar o Cemu, se a opção estava ligada. Desativar **Remote GamePad (LAN)** apaga todos os dispositivos pareados. O PIN muda a cada inicialização do servidor; os tokens dos dispositivos pareados não mudam.

## 3. Receber a tela do GamePad

Faça uma requisição HTTP persistente:

```http
GET /stream?token=<TOKEN> HTTP/1.1
Host: 192.168.1.10:26760
```

A resposta usa:

```http
HTTP/1.1 200 OK
Content-Type: multipart/x-mixed-replace; boundary=cemu-frame
X-Cemu-Return-Code: 5
X-Cemu-Status: connected
```

Cada parte contém um access unit H.264 no formato Annex B:

```http
--cemu-frame
Content-Type: video/h264
Content-Length: 24576
X-Cemu-Frame: 42
X-Cemu-Width: 854
X-Cemu-Height: 480

<exatos 24576 bytes do access unit H.264>
```

O separador final da parte é `\r\n`. O parser deve localizar o cabeçalho, ler exatamente `Content-Length` bytes binários e então continuar procurando o próximo separador. Não dependa dos limites dos pacotes TCP: cabeçalhos e access units podem chegar divididos entre várias leituras. Partes `text/plain` com `X-Cemu-Heartbeat: 1` são apenas keep-alive e devem ser descartadas.

O mesmo multipart também transporta o áudio destinado ao alto-falante do Wii U GamePad. As partes de áudio podem aparecer intercaladas com quadros H.264 e usam PCM16 little-endian, estéreo, 48 kHz:

```http
--cemu-frame
Content-Type: audio/pcm
Content-Length: 2304
X-Cemu-Audio-Sample-Rate: 48000
X-Cemu-Audio-Channels: 2
X-Cemu-Audio-Format: s16le

<2304 bytes PCM16 estéreo little-endian, 12 ms>
```

O cliente deve tratar `video/h264` e `audio/pcm` como tipos de parte independentes, sempre consumindo exatamente `Content-Length` bytes antes de procurar o próximo separador. A ausência de quadros H.264 não encerra o canal de áudio: alguns jogos não atualizam a tela DRC, mas continuam enviando áudio e aceitando comandos. No Android, reproduza PCM16 estéreo a 48 kHz em um `AudioTrack` no modo `MODE_STREAM`. Ao encerrar o stream, descarte a fila de áudio e libere o dispositivo de reprodução.

`X-Cemu-Frame` é um contador crescente; `X-Cemu-Width` e `X-Cemu-Height` informam a resolução codificada. O fluxo é limitado a até 60 FPS. O servidor conserva apenas o quadro mais recente antes da codificação, evitando acumular atraso quando o encoder fica momentaneamente mais lento. O H.264 usa perfil Baseline, baixa complexidade, GOP de até 120 quadros e bitrate-alvo de 8 Mbit/s (máximo configurado de 12 Mbit/s). SPS/PPS são enviados junto aos quadros-chave para permitir inicialização e recuperação do decoder.

**Decodificação:** em Android, use `MediaCodec` com `video/avc` e saída diretamente para uma `Surface`; evite criar um `Bitmap` e desenhar cada quadro na CPU. Em outros clientes, use um decoder H.264 que aceite access units Annex B. A câmera usa RGB888 cru no sentido Cliente → Cemu; o vídeo da tela do GamePad é um fluxo H.264 independente.

A captura é feita a partir da textura DRC do renderizador do Cemu (OpenGL, Vulkan ou Metal), não de uma janela do desktop. O cliente não precisa que a janela secundária do GamePad esteja visível.

## 4. Enviar os controles por UDP

Envie datagramas para o endereço do Cemu e a `udp_port` retornada no pareamento. O pacote de controle é:

```text
CGP1\n + JSON UTF-8 compacto
```

Os cinco bytes iniciais são exatamente `C`, `G`, `P`, `1`, `LF` (`0x43 0x47 0x50 0x31 0x0A`). O JSON deve caber em um datagrama UDP de até 1500 bytes. Envie preferencialmente a 60 Hz (ou mais), inclusive quando nada mudar, para manter a sessão ativa.

Exemplo completo:

```json
{
  "token": "0123456789abcdef0123456789abcdef",
  "seq": 120,
  "buttons": 32768,
  "left": [-0.25, 0.60],
  "right": [0.0, 0.0],
  "triggers": [0.0, 0.35],
  "touch": {"down": true, "x": 0.5, "y": 0.5},
  "mic": false,
  "screen": false,
  "battery": 87,
  "motion": {
    "accel": [0.0, 0.0, 1.0],
    "gyro": [0.0, 0.0, 0.0],
    "orientation": [0.0, 0.0, 0.0],
    "attitude": [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0],
    "magnet": [0.0, 0.0, 0.0],
    "magnitude": 1.0,
    "acceleration": 0.0
  }
}
```

### Campos

| Campo | Tipo | Descrição |
|---|---|---|
| `token` | string | Token retornado pelo pareamento; obrigatório. |
| `seq` | uint32 | Contador crescente do cliente; obrigatório. O Cemu descarta números repetidos/antigos. Faça o contador dar wrap de 32 bits naturalmente. |
| `buttons` | uint32 | Máscara de botões conforme a tabela abaixo. |
| `left` | `[x,y]` | Stick esquerdo, valores entre `-1.0` e `1.0`. |
| `right` | `[x,y]` | Stick direito, valores entre `-1.0` e `1.0`. |
| `triggers` | `[L,R]` | Valores analógicos entre `0.0` e `1.0`. O VPAD do Cemu expõe L/R como botões digitais; o limiar usado é `0.5`. |
| `touch` | object | `down` indica contato; `x` e `y` são coordenadas normalizadas de `0.0` a `1.0`, origem no canto superior esquerdo. |
| `mic` | bool | Indica que o microfone remoto está ativado. Envie `CMIC` enquanto estiver ativo. |
| `screen` | bool | Estado do botão/controle de tela do GamePad. |
| `battery` | uint | Nível de bateria de `0` a `100`. |
| `motion` | object | Opcional. Sensores de movimento do GamePad; `accel` e `gyro` são necessários para habilitar a amostra remota. |

Se nenhum pacote de controle autenticado chegar durante 250 ms, o Cemu considera os controles remotos desconectados e deixa de aplicar o estado remoto. Envie estados completos, não deltas: isso garante que botões soltos e sticks centralizados sejam refletidos corretamente após perda de datagramas.

### Máscara de botões (`buttons`)

Os valores devem ser combinados com OR bit a bit (`|`).

| Botão | Máscara |
|---|---:|
| A | `0x00008000` |
| B | `0x00004000` |
| X | `0x00002000` |
| Y | `0x00001000` |
| L | `0x00000020` |
| R | `0x00000010` |
| ZL | `0x00000080` |
| ZR | `0x00000040` |
| + | `0x00000008` |
| − | `0x00000004` |
| HOME | `0x00000002` |
| D-pad cima | `0x00000200` |
| D-pad baixo | `0x00000100` |
| D-pad esquerda | `0x00000800` |
| D-pad direita | `0x00000400` |
| Clique stick direito | `0x00020000` |
| Clique stick esquerdo | `0x00040000` |
| Stick esquerdo cima | `0x10000000` |
| Stick esquerdo baixo | `0x08000000` |
| Stick esquerdo esquerda | `0x40000000` |
| Stick esquerdo direita | `0x20000000` |
| Stick direito cima | `0x01000000` |
| Stick direito baixo | `0x00800000` |
| Stick direito esquerda | `0x04000000` |
| Stick direito direita | `0x02000000` |

Na maioria dos casos, basta enviar os quatro eixos analógicos; o Cemu deriva os bits direcionais dos sticks com histerese. Os bits direcionais continuam disponíveis para casos em que o cliente queira enviar um D-pad separado.

## 5. Giroscópio, acelerômetro e orientação

O Cemu injeta estes dados diretamente em `VPADStatus`; ele não faz a fusão dos sensores do smartphone nem transforma coordenadas do Android automaticamente. O cliente deve converter a orientação do sensor para o referencial do Wii U GamePad antes de enviar.

- `accel`: vetor de aceleração no referencial VPAD, com o mesmo padrão/unidade que o backend de movimento local do Cemu. O caminho local inverte X e Y e mantém Z; portanto, o cliente deve enviar os valores **já convertidos para VPAD**.
- `gyro`: vetor `gyroChange` em rotações por segundo, isto é, radianos por segundo divididos por `2π`, também já no referencial VPAD. A conversão aplicada pelo backend de movimento local é `[-gx/(2π), -gy/(2π), +gz/(2π)]`, quando `gx/gy/gz` são rad/s do referencial interno do Cemu. Faça primeiro a conversão de eixos Android → VPAD.
- `orientation`: os três valores usados pelo Cemu para yaw/pitch/roll, em rotações (uma volta completa equivale a `1.0`). No backend local, yaw e pitch recebem inversão de sinal e deslocamento de `-0.5`; roll mantém o sinal. Para reproduzir exatamente o backend local, use `[-yaw/(2π)-0.5, -pitch/(2π)-0.5, roll/(2π)]` depois de colocar os ângulos no referencial interno.
- `attitude`: nove floats representando as três linhas dos vetores `VPADStatus.dir.x`, `.y` e `.z`, na ordem row-major. Envie a matriz de atitude já no referencial VPAD. O Cemu a copia diretamente.
- `magnet`: vetor do magnetômetro, já no referencial VPAD.
- `magnitude`: magnitude da aceleração.
- `acceleration`: fator de aceleração calculado pelo cliente.

O backend de movimento local do Cemu filtra ruído do giroscópio abaixo de `0.012 rad/s` antes da conversão. O servidor remoto não aplica esse filtro; o cliente deve fazê-lo se desejar o mesmo comportamento. Se não houver sensores disponíveis, omita `motion` ou envie-o com valores estáveis e corretos; não invente uma matriz de orientação.

## 6. Câmera do dispositivo → câmera do Wii U GamePad

A rota de câmera recebe uma imagem do sensor traseiro/frontal do dispositivo. Ela **não** é o vídeo que o Cemu envia ao cliente; é o fluxo inverso, para jogos que usam a câmera do GamePad.

Envie um quadro RGB888 cru de 640×480 por requisição:

```http
POST /camera-rgb?token=<TOKEN> HTTP/1.1
Host: 192.168.1.10:26760
Content-Type: application/octet-stream
Content-Length: 921600

<921600 bytes RGB888>
```

- O corpo tem exatamente 921.600 bytes (640 × 480 × 3), sem padding por linha.
- Resolução produzida pelo cliente Android: 640×480.
- A resposta de sucesso é `204 No Content`.
- O Cemu mantém o quadro mais recente por até 750 ms e o redimensiona para a superfície solicitada pelo jogo.
- Envie na taxa configurada no app (normalmente 12–15 quadros/s); a câmera é independente do stream H.264 da tela.

O quadro é enviado como RGB888 cru para `/camera-rgb`. O Cemu converte para NV12 linear com pitch 768, esperado pela superfície da câmera do Wii U. O caminho atual só grava superfícies com `tileMode == 0` e `pixelFormat == 0`; layouts diferentes são ignorados. O contrato da câmera do Wii U define a superfície submetida e o callback do quadro como NV12. [Referência técnica](https://wiiubrew.org/wiki/Camera.rpl).

## 7. Microfone do dispositivo → microfone do GamePad

O áudio é enviado por UDP para a mesma porta de entrada. O datagrama tem este layout:

```text
4 bytes  ASCII "CMIC"
32 bytes token ASCII hexadecimal
N bytes  PCM signed 16-bit little-endian, mono, 32000 Hz
```

O payload de áudio deve ter tamanho par. Para reduzir overhead e latência, envie blocos pequenos, por exemplo 320 amostras (10 ms, 640 bytes) por datagrama. Não exceda o limite UDP de 1500 bytes incluindo o cabeçalho de 36 bytes.

No Android, use `AudioRecord` em PCM 16-bit mono a 32 kHz. Enquanto o microfone estiver ativo, mantenha `"mic": true` nos pacotes `CGP1` e envie os pacotes `CMIC`. Quando desativado, envie `"mic": false` e pare o fluxo. O Cemu consome 96 amostras por atualização de 3 ms e preenche com silêncio se não houver amostras suficientes.

## 8. Vibração (rumble) → dispositivo

O Cemu envia a resposta de rumble para o endereço/porta UDP de origem do último pacote `CGP1` autenticado. O pacote tem exatamente cinco bytes:

```text
4 bytes  ASCII "CRMB"
1 byte   estado: 0 = desligado, 1 = ligado
```

Use o mesmo socket UDP para enviar controles e receber rumble, ou garanta que o socket de recepção esteja ligado à mesma porta de origem usada nos datagramas `CGP1`. No Android, encaminhe `1`/`0` ao serviço de vibração do dispositivo. O Cemu envia apenas mudanças de estado, não um fluxo periódico.

## 9. Códigos de retorno e estados

O protocolo usa `return_code` como resultado estruturado. Em respostas JSON, o campo `status` é um identificador legível para logs e `message` é somente uma descrição para o usuário. O cliente deve tomar decisões usando `return_code`, nunca comparando o texto da mensagem.

| Código | Identificador | Significado | Origem |
|---:|---|---|---|
| `0` | `already_connected` | Conexão recusada porque outro GamePad já ocupa a sessão exclusiva. | HTTP `409` de `/stream`. |
| `1` | `not_paired` | Token/identidade não corresponde a um GamePad pareado. | HTTP `403` de `/resume` ou `/stream`. |
| `2` | `invalid_pin` | PIN de pareamento incorreto. | HTTP `403` de `/pair`. |
| `3` | `unknown` | Erro não classificado ou identidade inválida. | Erros locais do cliente e HTTP `400` de `/pair`. |
| `4` | `paired` | Pareamento ou retomada de pareamento concluída. | JSON `200` de `/pair` ou `/resume`. |
| `5` | `connected` | Conexão exclusiva de vídeo aceita pelo Cemu. | Cabeçalho `X-Cemu-Return-Code: 5` na resposta `200` de `/stream`. |
| `6` | `reconnecting` | O cliente perdeu temporariamente o stream e está tentando reconectar. | Estado local emitido pelo cliente Android. |
| `7` | `connection_lost` | O cliente excedeu a janela de reconexão e encerrou a sessão. | Estado local emitido pelo cliente Android. |

Os códigos `0` a `5` são resultados da comunicação com o Cemu. Os códigos `6` e `7` são estados de ciclo de vida produzidos pelo cliente Android: o Cemu não envia esses códigos por HTTP. O cliente atual aguarda até 15 segundos durante a reconexão antes de encerrar a sessão e retornar à tela principal.

O gerenciador **Options → Manage paired GamePads** permite adicionar um novo dispositivo, remover dispositivos pareados e consultar a data/hora da última conexão. Ao desativar **Options → Remote GamePad (LAN)**, o servidor para e todos os pareamentos são apagados da configuração.

## 10. Exemplo de ciclo de vida do cliente

1. No primeiro uso, o usuário escaneia o QR exibido pelo Cemu (ou digita IP, porta e PIN). O app cria um `device_id` persistente.
2. O app faz `GET /pair?pin=...&device_id=...`, armazena o token de forma persistente e lê `udp_port`. Nas conexões seguintes, faz `GET /resume?device_id=...&token=...` sem solicitar PIN.
3. O app conecta `GET /stream?token=...`, lê access units H.264 do multipart e os entrega a um decoder `video/avc` (no Android, `MediaCodec` com saída em `Surface`); partes `audio/pcm` são encaminhadas ao reprodutor PCM estéreo de 48 kHz. O stream deve permanecer conectado mesmo quando o jogo não produzir quadros DRC.
4. Um loop de entrada a 60–120 Hz envia `CGP1\n` + JSON com sequência crescente e estado completo.
5. Um receiver UDP trata `CRMB` e aciona a vibração.
6. Se o usuário habilitar a câmera, um produtor envia RGB888 cru de 640×480 para `/camera-rgb?token=...`. O servidor alimenta a superfície NV12 do Wii U.
7. Se habilitar o microfone, um `AudioRecord` envia blocos PCM usando o pacote `CMIC`.
8. Ao sair, feche streams e sockets. Desativar **Options → Remote GamePad (LAN)** para o servidor e apaga todos os dispositivos pareados. Para remover somente um dispositivo, use **Options → Manage paired GamePads** no Cemu.

### Pseudocódigo para o loop UDP

```kotlin
var sequence = 0L
while (connected) {
    val state = readCompleteControllerState()
    val json = JSONObject().apply {
        put("token", sessionToken)
        put("seq", sequence.toLong() and 0xffffffffL)
        put("buttons", state.buttonMask)
        put("left", JSONArray(listOf(state.leftX, state.leftY)))
        put("right", JSONArray(listOf(state.rightX, state.rightY)))
        put("triggers", JSONArray(listOf(state.leftTrigger, state.rightTrigger)))
        put("touch", JSONObject().apply {
            put("down", state.touchDown)
            put("x", state.touchX)
            put("y", state.touchY)
        })
        put("mic", state.micEnabled)
        put("screen", state.screenButton)
        put("battery", state.batteryPercent)
        // Adicione "motion" quando houver uma amostra completa e válida.
    }.toString()

    val payload = "CGP1\n$json".toByteArray(Charsets.UTF_8)
    udpSocket.send(DatagramPacket(payload, payload.size, cemuAddress, udpPort))
    sequence = (sequence + 1) and 0xffffffffL
    delay(8) // ~120 Hz; 16 ms (~60 Hz) também é adequado.
}
```

## 11. Segurança, compatibilidade e limitações desta versão

- O servidor usa HTTP sem TLS e UDP sem criptografia. O PIN/token impede conexões casuais, mas não protege contra alguém que monitore ou controle a rede local. Use somente em uma LAN confiável; não encaminhe as portas para a Internet.
- O servidor mantém vários dispositivos confiáveis, mas permite apenas um dispositivo ativo por vez. Um segundo dispositivo pode ser pareado enquanto o serviço está habilitado; ele só assume a sessão quando o dispositivo ativo desconectar ou deixar de enviar entrada por tempo suficiente.
- O vídeo usa H.264 Baseline por OpenH264; não há fallback PNG para o stream da tela. A câmera usa RGB888 cru em 640×480. A latência real depende também do encoder/decoder e da rede.
- A implementação cobre botões, sticks, gatilhos digitais via limiar, toque, acelerômetro, giroscópio, orientação, magnetômetro, tela DRC H.264, áudio DRC PCM16 estéreo de 48 kHz, câmera, microfone, bateria, estado de tela e rumble.
- NFC/amiibo, IR e protocolos de acessórios adicionais não fazem parte desta primeira versão.
- Os formatos de câmera são restritos às superfícies lineares NV12 descritas acima.
