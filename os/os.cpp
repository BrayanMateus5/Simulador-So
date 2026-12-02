#include <stdexcept>
#include <string>
#include <string_view>

#include <cstdint>
#include <cstdlib>

#include "../config.h"
#include "../lib.h"
#include "os.h"
#include "os-lib.h"
#include <vector>
#include <array>
#include "memoria.h"

namespace OS
{

	static Arch::Cpu *cpu = nullptr;
	static std::string line_buffer;
	
	//----------------Estrutura de processos

	//cada processo tem uma ficha com tudo que precisa para rodar, como estado, memórias, registradores e pc.
	enum class Estado
	{
		Executando,
		Pronto,
		Bloqueado,
		Morto
	};

	struct Process
	{
		// FICHA (PCB) de cada processo: tudo que o escalonador guarda para poder
		// pausar um programa e retomá-lo depois, exatamente do ponto em que parou.
		//   nome           -> nome do arquivo .bin, ex.: "sleep.bin"
		//   estado         -> Executando, Pronto, Bloqueado ou Morto (ver enum Estado)
		//   pc             -> próxima instrução a executar
		//   pid            -> número que identifica o processo (usado pelo ps e pelo kill)
		//   registradores  -> valores dos registradores gerais no momento da pausa
		//   page_table     -> tabela de páginas (memória virtual) deste processo
		//   proxima_pagina -> próxima página virtual livre, usada pela syscall 4
		std::string nome;
		Estado estado = Estado::Morto;
		uint16_t pc = 1;
		uint16_t pid;
		std::array<uint16_t, Config::nregs> registradores = {};
		uint16_t acordar_em = 0; // segundos desde o boot em que o processo deve acordar (só vale se estiver Bloqueado)

		PageTable page_table;
		uint16_t proxima_pagina = 0;
	};
	// TABELA DE PROCESSOS: guarda a ficha (PCB) de até 8 processos.
	//   Ficha 0: sempre o idle.bin. Roda quando nenhum outro processo está Pronto.
	//   Fichas 1 a 7: programas iniciados pelo comando 'run'.
	static constexpr uint16_t max_processos = 8;

	static std::array<Process, max_processos> processos;
	static uint16_t atual = 0;  // índice da ficha de quem está com a CPU agora
	static uint16_t proximo_pid = 1;  // PID que será dado ao próximo 'run' (o idle tem PID 0)

	// TROCA DE CONTEXTO: é o que permite pausar um programa e retomá-lo depois.
	// salvar_contexto:    copia a CPU para a ficha do processo atual (PC e registradores).
	// restaurar_contexto: copia a ficha do processo que vai rodar para a CPU e
	//                     liga a memória virtual com a tabela de páginas dele.
	void salvar_contexto()
	{
		processos[atual].pc = cpu->get_pc();
		for (uint32_t i = 0; i < Config::nregs; i++)
			processos[atual].registradores[i] = cpu->get_gpr(i);
	}
	void restaurar_contexto()
	{
		cpu->set_vmem_mode(VmemMode::Paging);
		cpu->set_page_table(&processos[atual].page_table);

		cpu->set_pc(processos[atual].pc);
		for (uint32_t i = 0; i < Config::nregs; i++)
			cpu->set_gpr(i, processos[atual].registradores[i]);
	}

	//------Divide o programa em páginas de 16 words, aloca frames para cada página e copia o conteúdo do programa para a memória física.
	static void carrega_programa(const std::string &nome, const uint16_t indice)
	{
		// faz a leitura do bin para um vetor de palavras
		std::vector<uint16_t> programa = Lib::load_from_disk_to_16bit_buffer(nome);

		liberar_tabela(processos[indice].page_table); // liberação de frames ocupados do processo anterior

		const uint16_t num_paginas = (programa.size() + Config::page_size - 1) / Config::page_size; // declaração de num_paginas

		for (uint16_t pagina = 0; pagina < num_paginas; pagina++)
		{
			const int frame = alocar_frame(); // procura e faz a reserva de um frame vazio e devolve um valor
			if (frame == -1)
			{
				terminal_println(cpu, Terminal::Kernel, "Sem memoria fisica livre");
				return;
			}
			mapear_pagina(processos[indice].page_table, pagina, frame);

			for (uint16_t i = 0; i < Config::page_size; i++) // cria um loop de cópias
			{
				const uint32_t posicao = pagina * Config::page_size + i;
				const uint16_t endereco_fisico = frame * Config::page_size + i;
				const uint16_t valor = (posicao < programa.size()) ? programa[posicao] : 0;

				cpu->pmem_write(endereco_fisico, valor);
			}
		}

		processos[indice].pc = 1;
		processos[indice].registradores = {};
		processos[indice].proxima_pagina = num_paginas;
	}
	// Encerra um processo: libera a memória (frames) dele e marca a ficha como Morta.
	// Se ele era o processo com a CPU, a CPU vai direto para o idle.
	// NOTA: aqui NÃO chama escalonar(). Por isso outro processo Pronto só ganha a CPU
	// no próximo apito do timer (pode levar um quantum inteiro). Melhoria possível:
	// chamar escalonar() aqui, do mesmo jeito que a syscall 6 faz.
	static void finaliza_processo(const uint16_t indice)
	{
		processos[indice].estado = Estado::Morto;
		liberar_tabela(processos[indice].page_table);
		// Só mexe na CPU se o processo encerrado for justamente o que estava rodando.
		if (indice == atual)
		{
			atual = 0;
			processos[0].estado = Estado::Executando;
		}
		terminal_println(cpu, Terminal::Kernel, "Processo finalizado ", processos[indice].nome);
	}

	static int procurar_ficha_livre()
	{
		for (uint16_t i = 1; i < max_processos; i++)
		{
			if (processos[i].estado == Estado::Morto)
			{
				return i;
			}
		}
		return -1;
	}

	static int procurar_pid(const uint16_t pid)
	{
		for (uint16_t i = 1; i < max_processos; i++)
		{
			if (processos[i].estado != Estado::Morto && processos[i].pid == pid)
			{
				return i;
			}
		}
		return -1;
	}

	static const char* texto_estado(Estado estado)
	{
		switch (estado)
		{
		case Estado::Executando:
			return "Executando";
		case Estado::Pronto:
			return "Pronto";
		case Estado::Bloqueado:
			return "Bloqueado";
		case Estado::Morto:
			return "Morto";
		default:
			return "Desconhecido";
		}
	}

	//----------------------------parte onde inicia o sistema operacional, carrega o idle.bin e imprime as mensagens iniciais
	void boot(Arch::Cpu *cpu_ptr)
	{
		cpu = cpu_ptr; // guarda o ponteiro para utilizar depois

		terminal_println(cpu, Terminal::Command, "Type commands here"); // mensagem
		terminal_println(cpu, Terminal::App, "Apps output here");		// de cada
		terminal_println(cpu, Terminal::Kernel, "Kernel output here");	// terminal
		carrega_programa("idle.bin", 0); // carrega o idle.bin no processo 0
		processos[0].estado = Estado::Executando;
		processos[0].nome = "idle.bin";
		processos[0].pid = 0;
		restaurar_contexto();
	}

	// ----o terminal de comandos, ele recebe o comando digitado, separa o comando do argumento e executa a ação correspondente.
	static void interpretar_comando(const std::string &cmd)
	{
		// faz a separação do comando e argumento
		std::string comando = cmd;
		std::string argumento = "";

		size_t espaco = cmd.find(' ');
		if (espaco != std::string::npos) // verificou se há espaço
		{
			comando = cmd.substr(0, espaco);
			argumento = cmd.substr(espaco + 1);
		}
		if (comando == "help") // a lista de comandos
		{
			terminal_println(cpu, Terminal::App, "Comandos que podem te ajudar: ");
			terminal_println(cpu, Terminal::App, "help - mostra os comandos");
			terminal_println(cpu, Terminal::App, "ola - mostra uma mensagem");
			terminal_println(cpu, Terminal::App, "clear - limpa a tela");
			terminal_println(cpu, Terminal::App, "run <nome> - carrega e executa <nome>.bin");
			terminal_println(cpu, Terminal::App, "timer <ciclos> - configura o intervalo do relogio");
			terminal_println(cpu, Terminal::App, "kill <PID> - finaliza o processo");
			terminal_println(cpu, Terminal::App, "exit - Fecha o simulador");
			terminal_println(cpu, Terminal::App, "ps - lista os processos");
		}
		else if (comando == "ola")
		{
			terminal_println(cpu, Terminal::App, "Ola");
		}
		else if (comando == "clear")
		{
			for (int i = 0; i < 50; i++)

				terminal_print(cpu, Terminal::App, '\n');
		}

		else if (comando == "run")
		{
			if (argumento == "") // acabou digitando run sem argumento
				terminal_println(cpu, Terminal::App, "Uso: run <nome_do_programa>");
		
			else 
			{
				const int ficha = procurar_ficha_livre();
				if (ficha == -1)
				{
					terminal_println(cpu, Terminal::App, "Tabela de processos cheia, finalize algum processo antes de iniciar outro.");
				}
			else
			{
				carrega_programa(argumento + ".bin", ficha);
				processos[ficha].nome = argumento + ".bin";
				processos[ficha].pid = proximo_pid++;
				processos[ficha].estado = Estado::Pronto;
				terminal_println(cpu, Terminal::App, "Processo ", processos[ficha].nome, " iniciado com PID ", processos[ficha].pid);
			}
		}
	}
		
		else if (comando == "exit")
		{
			cpu->turn_off();
		}
		
		else if (comando == "kill")
		{
			if (argumento == "")
			{
				terminal_println(cpu, Terminal::App, "Uso: kill <PID>");
			}
			else
			{
				try
				{
				int pid = std::stoi(argumento);
				if (pid == 0)
				{
					terminal_println(cpu, Terminal::Kernel, "O idle.bin nao pode ser finalizado.");
				}
				else
				{
					const int ficha = procurar_pid(pid);
					if (ficha == -1)
					{
						terminal_println(cpu, Terminal::Kernel, "PID ", pid, " nao encontrado.");
						}
						else
						{
							finaliza_processo(ficha);
						}
					}
				}
				catch (...)
				{
					terminal_println(cpu, Terminal::Kernel, "PID invalido: ", argumento);
				}
			}
		}
		else if (comando == "timer")
		{
			if (argumento == "")
			{
				terminal_println(cpu, Terminal::App, "Uso: timer <ciclos>");
			}
			else
			{
				try
				{
					int ciclos = std::stoi(argumento);
					if (ciclos < 1 || ciclos > 65535)
					{
						terminal_println(cpu, Terminal::App, "Valor de ciclos invalido. Deve ser entre 1 e 65535.");
					}
					else
					{
						cpu->write_io(IO_Port::TimerInterruptCycles, static_cast<uint16_t>(ciclos));
						terminal_println(cpu, Terminal::App, "Intervalo do relogio configurado para ", ciclos, " ciclos.");
					}
				}
			
				catch (...)
				{
					terminal_println(cpu, Terminal::App, "Número de ciclos inválido: ", argumento);
				}
			}
		}
		else if (comando == "ps")
		{
			terminal_println(cpu, Terminal::Kernel, "Processos em execucao:");
			for (int i = 0; i < max_processos; i++)
			{
				if (processos[i].estado != Estado::Morto)
				{
					terminal_println(cpu, Terminal::Kernel, " - ", processos[i].nome, " (PID: ", processos[i].pid, ", Estado: ", texto_estado(processos[i].estado), ", PC: ", processos[i].pc, ")");
				}
			}
		}
		
		else
		{
			terminal_println(cpu, Terminal::App, "Unknown command: ", cmd);
		}
	}
	// Acorda os processos Bloqueados cujo horário de acordar já chegou.
	// É chamada pelo escalonador a cada apito do timer, ANTES de escalonar(), para que
	// um processo que acabou de acordar já possa disputar a CPU nesta mesma rodada.
	// 'acordar_em' e 'agora' são segundos contados desde que o simulador foi iniciado.
	// Como só roda no apito, o sleep acorda no PRIMEIRO apito depois do horário,
	// e não exatamente no segundo pedido.
	static void acordar_processos()
	{
		const uint16_t agora = cpu->read_io(IO_Port::TimerGetTimeSeconds);
		for (uint16_t i = 1; i < max_processos; i++)
		{
			if (processos[i].estado == Estado::Bloqueado && processos[i].acordar_em <= agora)
			{
				processos[i].estado = Estado::Pronto;
				terminal_println(cpu, Terminal::Kernel, "Processo ", processos[i].nome, " acordou.");
			}
		}
	}

	// ESCALONADOR (Round-Robin): decide qual processo usa a CPU agora.
	//
	// Ideia: procurar a próxima ficha LOGO DEPOIS de quem estava com a CPU e andar em roda.
	// Ex.: se o atual é a ficha 5, a ordem de busca é 6, 7, 0, 1, 2, 3, 4.
	// A ficha 0 (idle) é pulada, pois só roda quando ninguém mais está Pronto.
	// Quem acabou de rodar fica por último na fila, então ninguém fura a vez.
	//
	// Passo 1: achou um processo Pronto? Ele vira Executando e passa a ser o atual.
	// Passo 2: não achou ninguém? Quem está com a CPU continua, ou a CPU vai para o idle.
	static void escalonar()
	{
		// Visita as outras 7 fichas, começando pela que vem logo depois do atual.
		// O próprio atual (i = 0) não entra aqui; ele é tratado no passo 2.
		for(uint16_t i = 1; i < max_processos; i++)
		{
			// candidata da vez. O % faz a conta dar a volta na roda (depois da 7 vem a 0).
			const uint16_t proximo = (atual + i) % max_processos;
			// Achou uma ficha Pronto? (a 0, do idle, nunca é escolhida aqui)
			if ( proximo != 0 && processos[proximo].estado == Estado::Pronto)
			{
				// Quem tinha a CPU volta para o sofá (Pronto).
				// Só mexemos em quem ainda está Executando: se ele acabou de dormir (Bloqueado)
				// ou morreu, o estado dele já é outro e precisa ser mantido.
				if (processos[atual].estado == Estado::Executando)
				{
					processos[atual].estado = Estado::Pronto;
				}
					processos[proximo].estado = Estado::Executando;
				atual = proximo;
				return;
				
			}
		}
		// Ninguém estava Pronto. Dois casos possíveis:
		// - O atual ainda está Executando: ele é o único que quer a CPU, então continua.
		// - O atual dormiu ou morreu: a CPU vai para o idle, que roda enquanto não há trabalho.
		if( processos[atual].estado != Estado::Executando)
		{
			atual = 0;
			processos[0].estado = Estado::Executando;
		}
	}

	// PONTO DE ENTRADA de todas as interrupções. Quem chama é o hardware, não o programa.
	// Sempre segue o mesmo esqueleto:
	//   1) salvar_contexto():    guarda o estado do processo que estava rodando.
	//   2) trata o evento:       tecla digitada, erro, timer...
	//   3) restaurar_contexto(): carrega na CPU a ficha de quem vai rodar agora.
	// Se o timer trocou de processo no passo 2, o passo 3 já carrega o novo.
	void interrupt(InterruptCode code)
	{
		salvar_contexto(); // salva o processo atual

		switch (code)
		{
		case InterruptCode::Keyboard:

		{
			const uint16_t typed = cpu->read_io(IO_Port::TerminalReadTypedChar);
			// aqui ele vai ler a tecla digitada e desarmar

			const char c = static_cast<char>(typed);
			// pega um número e transforma num char
			if (terminal_is_return(c))
			{ // aqui é onde o usuário aperta enter e a linha se completa

				interpretar_comando(line_buffer); // interpreta
				line_buffer.clear();
				// esvazia o local para um novo comando
			}
			else
			{
				// acumula no buffer
				line_buffer += c;
			}

			terminal_print(cpu, Terminal::Command, c); // printa na tela
			break;
		}
		case InterruptCode::CpuException:
		{
			const auto excecao = cpu->get_ref_cpu_exception(); // pega os detalhes da exceção

			// demand paging: a página foi reservada pela syscall 4 (Foo != 0), então entrega o frame agora
			auto &entrada = processos[atual].page_table[pagina_de(excecao.vaddr)];
			if (excecao.type == CpuException::Type::VmemPageFault && entrada[PteField::Foo] != 0)
			{
				const int frame = alocar_frame();
				if (frame != -1)
				{
					for (uint16_t i = 0; i < Config::page_size; i++)
						cpu->pmem_write(frame * Config::page_size + i, 0); // limpa o frame
					entrada.set(PteField::PhyFrameID, frame);
					entrada.set(PteField::Present, 1);
					break; // a CPU repete a instrução, que agora funciona
				}
			}

			terminal_println(cpu, Terminal::Kernel, "Excecao ", excecao.type, " no endereco virtual ", excecao.vaddr, " processo finalizado");
			finaliza_processo(atual);																									   // mata o processo e volta pro idle-bin

			break;
		}
		case InterruptCode::Timer:
		// Apito do timer = fim da fatia de tempo (quantum) do processo atual.
		// É isso que torna o sistema PREEMPTIVO: a troca acontece mesmo sem o programa pedir.
		// O quantum é 1024 ciclos por padrão; muda com o comando 'timer'.
		// Ordem: 1) acorda quem já dormiu o suficiente; 2) escolhe quem roda a seguir.
		acordar_processos();
		escalonar();

			break;

		}
		restaurar_contexto();
	}
		//as chamadas do sistema, o numero vai em r0 e o argumento em r1
	void syscall()
	{
		const uint16_t servico = cpu->get_gpr(0);

		switch (servico)
		{
		case 0: // pra fechar o processo
			finaliza_processo(atual);
			restaurar_contexto();
			break;

		case 1: // Esse imprime uma String
		{
			uint16_t vaddr = cpu->get_gpr(1); // endereço virtual

			while (true)
			{
				const int paddr = traduzir(processos[atual].page_table, vaddr); // traduz do virtual para o físico e verifica onde está

				if (paddr == -1)
					break;							// a pagina não existe, para
				const uint16_t ch = cpu->pmem_read(paddr); // lê o caracter

				if (ch == 0)
					break;

				terminal_print(cpu, Terminal::App, static_cast<char>(ch));
				vaddr++; // próximo passo
			}
			break;
		}
		case 2: // para uma nova linha
		{
			terminal_print(cpu, Terminal::App, '\n');
			break;
		}
		case 3: // faz a impressão de um int
		{
			terminal_print(cpu, Terminal::App, cpu->get_gpr(1));
			break;
		}
		case 4: // aloca memória: r1 = quantidade de words
		{
			const uint16_t words = cpu->get_gpr(1);
			const uint16_t paginas = (words + Config::page_size - 1) / Config::page_size;
			const uint16_t inicio = processos[atual].proxima_pagina;

			if (words == 0 || inicio + paginas > Config::ptes_per_table)
			{
				cpu->set_gpr(1, 0); // não deu certo
			}
			else
			{
				for (uint16_t i = 0; i < paginas; i++)
					reservar_pagina(processos[atual].page_table, inicio + i, (i == 0) ? 1 : 2);

				processos[atual].proxima_pagina = inicio + paginas;
				cpu->set_gpr(1, 1);                          // deu certo
				cpu->set_gpr(2, inicio * Config::page_size); // endereço virtual do bloco
			}
			break;
		}
		// Syscall 5 = desalocar um bloco criado pela syscall 4. r1 = endereço virtual do início do bloco.
		case 5:
		{
			const uint16_t vaddr = cpu->get_gpr(1);
			PageTable &tabela = processos[atual].page_table;
			uint16_t pagina = pagina_de(vaddr);

			// só aceita o início de um bloco: offset zero e marca 1 (a marca 2 é de continuação)
			if (offset_de(vaddr) != 0 || tabela[pagina][PteField::Foo] != 1)
			{
				cpu->set_gpr(1, 0); // não deu certo
				break;
			}

			// libera a primeira página e as de continuação (marca 2), até achar outro bloco ou o fim
			do
			{
				if (tabela[pagina][PteField::Present] == 1)
					liberar_frame(tabela[pagina][PteField::PhyFrameID]); // devolve o frame ao prédio
				tabela[pagina] = 0; // apaga a entrada da página
				pagina++;
			} while (pagina < Config::ptes_per_table && tabela[pagina][PteField::Foo] == 2);

			cpu->set_gpr(1, 1); // deu certo
			break;
		}
		// Syscall 6 = sleep(segundos). O programa pede em r1 quantos segundos quer dormir.
		// Ele sai da CPU por vontade própria, sem esperar o timer apitar.
		case 6: {
			const uint16_t agora = cpu->read_io(IO_Port::TimerGetTimeSeconds);
			// A syscall NÃO passa pelo interrupt() (que salva sozinho), então salvamos aqui.
			// O PC salvo já aponta para a instrução depois da syscall: ao acordar, ele continua dali.
			salvar_contexto();
			// Hora de acordar = agora + segundos pedidos (tudo em segundos desde o boot).
			processos[atual].acordar_em = agora + cpu->get_gpr(1);
			processos[atual].estado = Estado::Bloqueado;
			// Não espera o timer: escolhe outro processo AGORA, para não desperdiçar a CPU.
			escalonar();
			restaurar_contexto();
			break;
		}
		case 7:{  //retorna o tempo em segundos desde que o simulador foi iniciado
			const uint16_t tempo = cpu->read_io(IO_Port::TimerGetTimeSeconds);
			cpu->set_gpr(1, tempo);
			break;
		}
		}
	}
} // end namespace OS