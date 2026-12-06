# CrowIR (M5Stack StickS3)
![Descrição da imagem](/crowir.jpg)

Firmware ESP-IDF para capturar e reproduzir sinais IR pelo StickS3 e por uma interface web. Os códigos gravados continuam no NVS, com suporte aos comandos salvos anteriormente como `Com0`, `Com1` etc.

## Acesso à interface

Ao iniciar, o StickS3 cria o ponto de acesso `CrowIR` (senha `crowir00`). O portal redireciona as verificações HTTP para a página inicial; se o celular não abrir a tela do portal, acesse `http://192.168.4.1`. A página tem abas para comandos IR, configuração e webhooks. Os comandos são organizados por pasta e mostram o HEX quando disponível.

Na aba Configuração, informe o nome e a senha da rede local. O estado passa a conectado apenas depois que o CrowIR obtém um endereço IP; as credenciais só são salvas nesse momento. O ponto de acesso continua ativo. A página mostra o endereço local do aparelho: conecte o celular à mesma rede do roteador e abra esse endereço para continuar acessando o painel. Também é possível alterar o brilho, iniciar WPS, ligar/desligar o AP e apagar todos os comandos IR e webhooks.

Na tela do StickS3, o menu principal lista **Ler/gravar IR**, **Enviar IR**, **Webhook** e **Configuração**. B percorre os itens e A abre o selecionado. A lista de sinais de Enviar IR também usa B para percorrer e A para enviar. O cabeçalho mostra bateria e hora local (sincronizada pela internet). Ao capturar IR pela tela, o HEX aparece antes de gravar: A salva e B tenta novamente. O AP volta ligado após reiniciar; desligá-lo encerra a conexão web atual, e o menu físico permite religá-lo.

## Rotas para automação

As rotas aceitam chamadas na rede Wi-Fi do StickS3. Exemplo com `curl` (substitua o IP pelo endereço mostrado na página quando o StickS3 estiver conectado à sua rede):

```sh
curl -X POST http://192.168.4.1/api/ir/0
```

- `GET /api/commands` lista comandos e seus grupos.
- `POST /api/ir/{id}` envia o sinal gravado com aquele índice.
- `POST /api/webhook/{id}` executa um botão webhook.
- `POST /api/learn` com JSON `{"name":"Ligar","group":"TV"}` inicia a captura por até 15 segundos.
- `GET /api/status` informa o IP na rede configurada.

## Hardware e compilação

O receptor IR usa GPIO42 e o emissor GPIO46. O projeto usa M5Unified e `jorgecis/irremoteidf`.

```sh
idf.py set-target esp32s3
idf.py build
idf.py -p PORTA flash monitor
```

A tabela de partições está configurada para app único de 1,5 MB para acomodar Wi-Fi, servidor HTTP, WPS e IR. A partição NVS mantém o mesmo endereço e tamanho usados pelo firmware anterior.
