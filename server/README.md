# Servidor multiplayer do zelda3

Servidor TCP simples, em C, sem dependências. Ele guarda quem está online, repassa a posição e a pose do Link de cada jogador para os outros e decide se um golpe de espada entre jogadores vale (PvP).

## Compilar

- **Windows (Visual Studio):** `server\build_server.bat`, que gera `server\zelda3_server.exe`.
- **Linux/macOS:** `make -C server`, que gera `server/zelda3_server`.

## Rodar

```
zelda3_server [porta]
```

A porta padrão é 7171. Para jogar pela internet, libere essa porta TCP no firewall/roteador da máquina do servidor.

## Conectar o jogo

No `zelda3.ini`, seção `[Multiplayer]`:

```
Server = 127.0.0.1:7171
Name = Player
```

Para abrir dois jogos na mesma máquina, use nomes diferentes pela linha de comando:

```
zelda3.exe --server 127.0.0.1:7171 --name Alice
zelda3.exe --server 127.0.0.1:7171 --name Bob
```

## Regras do servidor

- O nome tem de 1 a 15 caracteres (letras, números, espaço, `_` ou `-`) e é único entre os jogadores online.
- Um golpe só conta se os dois jogadores estiverem no mesmo mapa, a no máximo 48 pixels um do outro, e se o atacante tiver espada.
- Cada atacante pode acertar no máximo um golpe a cada 300 ms.
- O dano depende da espada: 1/2, 1, 1 1/2 ou 2 corações.

## Teste

Com o servidor rodando:

```
python server/test_server.py
```

Esse teste simula dois clientes e confere login, nome repetido, repasse de estado e as regras de golpe.

## Protocolo

O protocolo está definido em `src/net_protocol.h` e é compartilhado entre o jogo e o servidor. Cada pacote tem um tamanho (u16), um opcode (u8) e o conteúdo, tudo em little endian.
