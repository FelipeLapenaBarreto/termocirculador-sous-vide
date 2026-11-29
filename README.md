# Termocirculador Sous Vide

Este projeto contém o firmware do protótipo baseado em ESP32.

## Recursos

- Controle liga/desliga seguro da resistência com histerese.
- Até 20 sensores DS18B20 válidos.
- Sensor da resistência usado para controle do aquecedor.
- Leituras individuais de todos os sensores disponíveis para as aplicações.
- Parada de emergência por sensor da resistência ausente ou temperatura igual ou superior a 80 C.
- Temporizador não bloqueante.
- Bluetooth Serial para comandos de controle e telemetria.
- Servidor web local e API HTTP.
- Modo de configuração via ponto de acesso.

## Configuração de rede

No primeiro uso, sem credenciais Wi-Fi salvas, o ESP32 cria:

- Rede: `Sous-Vide-Setup`
- Senha: `sousvide`
- Endereço: `192.168.4.1`

A interface web permite informar o nome da rede e a senha. As credenciais são persistidas no namespace `sous-vide` e o ESP32 reinicia automaticamente. O firmware inicia em STA somente quando já existem credenciais salvas.

## API HTTP

- `GET /` — interface web.
- `GET /api/status` — estado atual e leituras individuais dos sensores em JSON.
- `POST /api/start?t=60&m=60` — inicia a 60 C por 60 minutos; durações acima de 4320 minutos são limitadas a 3 dias.
- `POST /api/stop` — para o ciclo.
- `POST /api/reset` — libera o sistema após uma parada de emergência, somente com sensores válidos.
- `POST /api/wifi` — salva `ssid` e `password` e reinicia o ESP32.

## Bluetooth

Comandos aceitos:

- `STOP`
- `STATUS`
- `RESET`
- `<SET,60,3600>` — temperatura em C e duração em segundos; durações acima de 259200 segundos são limitadas a 3 dias.

O formato legado `<temperatura,duracao_em_ms>` não é aceito.

`STATUS` responde com uma linha JSON contendo `sensors`, uma lista de leituras. Cada elemento inclui `index`, o endereço ROM do DS18B20 em `address` e a temperatura em `temperature`; leituras inválidas são `null`. O índice 4 é o sensor da resistência no protótipo. O mesmo estado é enviado periodicamente pela conexão Bluetooth ativa e pode ser consultado em `GET /api/status`.

## Segurança

Mantenha o circuito protegido por aterramento, fusível adequado, contenção do TRIAC e componentes dimensionados para a tensão da rede. Este firmware não substitui proteção elétrica, térmica ou mecânica.
