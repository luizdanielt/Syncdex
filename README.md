# SyncDex

<p align="center"><img src="assets/logo-transparent.png" width="220" alt="SyncDex logo"></p>

Homebrew para Nintendo 3DS que lê o histórico de jogo do console e entrega
os dados ao celular pela rede local, sem precisar tirar o SD.

Abre o app, escaneia o QR Code da tela de cima com o celular no mesmo
Wi-Fi e pronto: abre uma página servida pelo próprio 3DS com estatísticas,
conquistas, jogos mais jogados e exportação em JSON, CSV ou no arquivo
cru `PlayHistory.dat`.

## Funcionalidades

- Histórico completo de jogo via serviço `ptm:play`
- Painel na tela inferior: eventos lidos, minutos jogados hoje, passos do
  pedômetro (24h) e jogo mais jogado
- Página no celular com total de horas, top jogos, últimos dias e conquistas
- Exportação JSON / CSV / `PlayHistory.dat`
- Backup somente-leitura dos saves dos jogos do SD (botão X), em
  `sdmc:/SyncDex/saves/<title_id>/`
- Banner 3D sem fundo no menu HOME, com animação simples de flutuar
- Fecha sozinho depois de baixar o arquivo cru

## Como usar

1. Instale o `syncdex.cia` pelo FBI (QR Code ou arquivo no SD).
2. Abra o SyncDex com o 3DS conectado ao Wi-Fi.
3. Escaneie o QR da tela superior com o celular, no mesmo Wi-Fi.
4. Veja as estatísticas e baixe o que quiser.

Requer 3DS com CFW (Luma3DS).

## Como compilar

Requer devkitPro/devkitARM e libctru.

```bash
make            # gera sync3ds.3dsx e sync3ds.smdh
```

O CIA é gerado com `makerom` usando `sync3ds.rsf`, o banner 3D
(`banner-scene.gltf` convertido para CGFX com o
[pycgfx](https://github.com/skyfloogle/pycgfx)) e o `bannertool`.

## Formato dos dados

Os eventos vêm do serviço `ptm:play`: registros de 12 bytes com
`title_id` e um campo `extra` (tipo do evento nos 4 bits baixos, minutos
desde 2000-01-01 no restante). O parser de referência em
`tools/parse_play_history.py` usa o mesmo algoritmo do app: pareia
launch/quit, desconta tempo suspenso no menu HOME, ignora applets,
descarta sessões acima de 12h e datas futuras.

## Como foi feito

Jogo limpo: o SyncDex foi feito com vibe coding, com ajuda de IA
(Muse e Gemini) escrevendo o código, e o Daniel dirigindo o projeto,
desenhando a logo, testando cada versão no console real e decidindo o
rumo. Foram 15 versões numa tarde, do primeiro protótipo que nem lia o
histórico até o banner 3D animado. O código está aqui como foi feito,
sem fingir que nasceu pronto.

## Licença

MIT. Veja `LICENSE`. O gerador de QR Code (`source/qrcodegen.*`) é de
Nayuki, também MIT.
