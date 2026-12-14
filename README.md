# SyncDex

Fiz esse app porque eu queria saber quanto tempo eu jogo no meu 3DS sem
precisar tirar o cartão SD toda vez. Ele lê o histórico de jogo do console
e mostra um QR Code na tela de cima. Você escaneia com o celular, no mesmo
Wi-Fi, e abre uma página com suas estatísticas. Dá pra baixar em JSON, CSV
ou o arquivo cru, o `PlayHistory.dat`.

Na tela de baixo ele mostra quantos eventos leu, quanto você jogou hoje,
seus passos das últimas 24 horas e qual é seu jogo mais jogado. Apertando
X ele faz backup dos saves dos jogos do SD, só copiando, sem mexer nos
originais. O backup vai pra `sdmc:/SyncDex/saves/`.

## Como usar

Instala o CIA pelo FBI, abre o app com o Wi-Fi ligado e escaneia o QR.
Só isso. Precisa de 3DS desbloqueado com Luma.

Quando você baixa o arquivo cru pela página, o app fecha sozinho. É de
propósito, eu quis que fosse um toque só.

## Como eu fiz

Vou ser sincero: eu não sou programador de 3DS. Fiz esse app em vibe
coding, com ajuda de IA escrevendo o código enquanto eu dizia o que
queria, desenhava a logo e testava cada versão no meu console. Foram umas
15 versões numa tarde só. A primeira nem lia o histórico, depois o
download ficava pausando, depois os tempos vieram inflados porque a conta
não descontava o tempo com o jogo suspenso no menu. Fui testando e
corrigindo até ficar do jeito que eu queria.

Se você manja de homebrew e ver algo estranho no código, provavelmente é
por isso. Aceito sugestão e correção.

## Compilando

Precisa do devkitPro com libctru. Um `make` gera o `.3dsx`. O CIA eu
gerei com o makerom, usando o `sync3ds.rsf` que tá aqui, e o banner 3D
veio do `banner-scene.gltf` convertido com o
[pycgfx](https://github.com/skyfloogle/pycgfx).

Em `tools/` tem um parser em Python que lê o `PlayHistory.dat` do mesmo
jeito que o app lê, caso você queira mexer nos dados fora do console.

## Licença

MIT. O gerador de QR Code em `source/qrcodegen.*` é do Nayuki, também MIT.
