#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <getopt.h>
#include <limits.h>
#include <time.h>
#include <sys/resource.h>
#include "symb_utils.h"
#include "sim.h"
#include "mtbdd_out.h"
#include "error.h"
#include "interface.h"
#include "norm_track.h"
#include "sim_mosf.h"
#include "medusa_debug.h"

/// Name of the output .dot file
#define OUT_FILE "res"
/// Name of the output file with the large numbers
#define LONG_NUMS_OUT_FILE "res-vars.txt"
/// Initial size of array for the separate output of large numbers
#define LONG_NUMS_MAP_INIT_SIZE 5
#define HELP_MSG \
" Usage: MEDUSA [options] \n\
\n\
 Options with no argument:\n\
 --help,            -h          show this message\n\
 --info,            -i          measure the simulation runtime and peak memory usage\n\
 --symbolic,        -s          perform symbolic simulation if possible\n\
 --probability,     -p          print |amp|^2 on res.dot terminals instead of amplitudes\n\
 --norm-error,      -e          enable tracking of the state vector norm during simulation\n\
 --tree-simulation, -t          use MOSF tree simulation instead of apply gates (needs USE_CXX=1)\n\
 \n\
 Options with a required argument:\n\
 --file,            -f          specify the input QASM file (default STDIN)\n\
 --nsamples,        -n          number of samples used for measurement (default 1024)\n\
 --seed,                        seed for sampling the measurements (default 1)\n\
 --norm-csv,        -c          CSV path for norm tracking (default 'norm_track.csv'; requires -e)\n\
 \n\
 Options with an optional argument:\n\
 --measure,         -m          perform measure operations at the end of the circuit;\n\
                                optional arg is the result file (default STDOUT)\n\
 \n\
 The MTBDD result is saved in the file 'res.dot'.\n\
 The evaluation of variables for large numbers is saved (if necessary) in 'res-vars.txt'.\n"

/**
 * Returns the peak physical memory usage of the process in kilobytes. For an unsupported OS returns -1.
 */
static long get_peak_mem()
{
    long peak = 0;
    #if defined(__unix__) || defined(__APPLE__)
        struct rusage rs_usage;
        if (getrusage(RUSAGE_SELF, &rs_usage) == 0) {
            peak = rs_usage.ru_maxrss;
        }
    #else
        // Unknown OS
        peak = -1;
    #endif
    return peak;
}

/* Closes an output file; false if anything written to it was lost. A full
 * disk often shows only here: what fits in the stdio buffer is written by
 * fclose, so a short file fails nowhere else. */
static bool close_output(FILE *f) {
    bool ok = !ferror(f);
    return (fclose(f) == 0) && ok;
}

int main(int argc, char *argv[])
{
    FILE *input = stdin;
    FILE *measure_output = stdout;
    bool opt_infile = false;
    bool opt_measure = false;
    bool opt_probability = false;
    sim_flags_t flags = { .opt_symb = false,
                          .opt_info = false };
    unsigned long samples = 1024;
    uint64_t seed = 1;

    char *norm_csv_path = NULL;
    bool norm_enabled  = false;

    bool use_tree_sim = false;

    
    int opt;
    /* Long-only options get values above any char, so none can be confused
     * with a short option's letter (as 'S' could with 's' for --symbolic). */
    enum { OPT_SEED = CHAR_MAX + 1 };
    static struct option long_options[] = {
        {"help",     no_argument,        0, 'h'},
        {"info",     no_argument,        0, 'i'},
        {"file",     required_argument,  0, 'f'},
        {"measure",  optional_argument,  0, 'm'},
        {"nsamples", required_argument,  0, 'n'},
        {"symbolic", no_argument,        0, 's'},
        {"probability", no_argument,     0, 'p'},
        {"norm-csv",   required_argument, 0, 'c'},
        {"tree-simulation", no_argument,  0, 't'},
        {"norm-error", no_argument,       0, 'e'},
        {"seed",       required_argument, 0, OPT_SEED},

        {0, 0, 0, 0}
    };
    char *endptr;
    while((opt = getopt_long(argc, argv, "hif:m::n:spc:et", long_options, 0)) != -1) {
        switch(opt) {
            case 'h':
                printf("%s\n", HELP_MSG);
                exit(0);
            case 'i':
                flags.opt_info = true;
                break; 
            case 'f':
                opt_infile = true;
                input = fopen(optarg, "r");
                if (input == NULL) {
                    error_exit("Invalid input file '%s'.\n", optarg);
                }
                break;
            case 'm':
                opt_measure = true;
                if (!optarg && optind < argc && argv[optind][0] != '-') {
                    optarg = argv[optind++];
                }
                if (optarg) {
                    measure_output = fopen(optarg, "w");
                    if (measure_output == NULL) {
                        error_exit("Invalid output file '%s'.\n", optarg);
                    }
                }
                break;
            case 'n':
                samples = strtoul(optarg, &endptr, 10);
                if (*endptr != '\0') {
                    error_exit("Invalid number of samples.\n");
                }
                break;
            case 's':
                flags.opt_symb = true;
                break;
            case 'p':
                opt_probability = true;
                break;
            case 'c': 
                norm_csv_path = optarg;
                break;
            case 'e': 
                norm_enabled = true;
                break;
            case 't':
                use_tree_sim = true;
                break;
            case OPT_SEED: {
                errno = 0;
                unsigned long long v = strtoull(optarg, &endptr, 10);
                // Digits only: strtoull would also take leading blanks and a sign,
                // and turn " -1" into 2^64 - 1.
                if (!isdigit((unsigned char)*optarg) || *endptr != '\0' || errno == ERANGE) {
                    error_exit("Invalid seed.\n");
                }
                seed = (uint64_t)v;
                break;
            }

            case '?':
                exit(1); // error msg already printed by getopt_long
        }
    }

    // Init:
    medusa_dbg_init();
    initPackage(0,0,0);
    setLeafPrintProb(opt_probability);
    if (flags.opt_symb) {
        init_symb_backend();
    }
    FILE *out = fopen(OUT_FILE".dot", "w");
    if (out == NULL) {
        error_exit("Cannot open the output file.\n");
    }
    if (norm_enabled) {
        if (norm_csv_path == NULL) {
            norm_csv_path = "norm_track.csv";
        }
        norm_track_init(norm_csv_path);
    }
    qBDD circ = qBDD_false();
    sim_info_t info;
    init_sim_info(&info);
    // Sim:
    struct timespec t_start, t_finish;
    double t_el;
    clock_gettime(CLOCK_MONOTONIC, &t_start); // Start the timer
    bool sim_successful = false;
    bool sim_rejected = false; // sim_file refused the input (and has said why)
    bool measure_ok = true;    // --measure drew its samples (or was not asked for)
    if (use_tree_sim) {
    #ifdef USE_MOSF
            printf("Parsing MOSF file and simulating...\n");
            sim_successful = sim_mosf_file(input, &circ, &flags, &info);
    #else
        fprintf(stderr, "MOSF support not compiled in (build with USE_CXX=1)\n");
        exit(1);
    #endif

    } else {   
        sim_status_t status = sim_file(input, &circ, &flags, &info);
        sim_successful = (status == SIM_OK);
        if (status != SIM_OK && status != SIM_NO_CIRCUIT) {
            /* What error_exit used to print before ending the process, now
             * with the input line. The run still ends with exit status 1,
             * but through the clean-up below, and without the --info
             * statistics of a run that did not happen. */
            fprintf(stderr, "ERROR: line %zu: %s\n", info.line, info.error);
            sim_rejected = true;
        }
    }
    if (sim_successful && opt_measure && info.is_measure) {
        sim_samples_t drawn;
        if (measure_all(samples, seed, circ, info.n_qubits, info.qubit_of_bit, &drawn) == SIM_OK) {
            print_samples(measure_output, &drawn);
            free_samples(&drawn);
        } else {
            fprintf(stderr, "ERROR: --measure: a probability is outside the range of this leaf "
                            "type (too many qubits in superposition); try an f80 or f128 build.\n");
            measure_ok = false;
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &t_finish); // End the timer
    long peak_mem = get_peak_mem();
    // Output:
#ifdef MEDUSA_DEBUG
    /* A full walk over the diagram, for the log only: release builds skip it
     * (it used to run after the timer, so it cost wall time but no Time=). */
    {
        double tp = sim_successful
            ? PROB_TO_D(qBDD_total_prob(circ, info.n_qubits)) : 0.0;
        MEDUSA_DBG(.cat = MEDUSA_DBG_NORM, .evt = "sim_done", .where = "main",
                   .use_bdd = 1, .bdd = (int)circ, .ref = medusa_dbg_bdd_ref((int)circ),
                   .is_false = qBDD_isFalse(circ), .leaves = qBDD_leafcount(circ),
                   .use_total = 1, .total = tp,
                   .use_n = 1, .n_qubits = info.n_qubits,
                   .use_loop = 1, .loop_idx = (int)info.n_loops,
                   .note = sim_successful ? "ok" : "sim_failed");
    }
#endif
    if (sim_successful) {
        lnum_map_init(LONG_NUMS_MAP_INIT_SIZE);
        q_fprintdot(out, circ);
        // Check if there are any large numbers outputted only as variables in the .dot file
        if (!lnum_map_is_empty()) {
            FILE *lnums_out = fopen(LONG_NUMS_OUT_FILE, "w");
            if (lnums_out == NULL) {
                error_exit("Cannot open the output file for the separate output for large numbers.\n");
            }
            lnum_map_print(lnums_out);
            if (!close_output(lnums_out)) {
                error_exit("An error occurred when writing " LONG_NUMS_OUT_FILE ".\n");
            }
        }
        lnum_map_clear();
    }

    t_el = get_time_el(t_start, t_finish);
    if (flags.opt_info && !sim_rejected) {
        printf("Time=%.3gs\n", t_el);
        #if defined(__unix__) || defined(__APPLE__)
            printf("Peak Memory Usage=%ldkB\n", peak_mem);
        #else
            printf("Peak Memory Usage not supported for this OS.\n");
        #endif
        if (info.n_loops > 0) {
            printf("\nLoop time stats:\n");
            for (size_t i = 0; i < info.n_loops; i++) {
                printf("  Loop[%zu] - Total time=%.3gs", i, info.t_el_loop[i]);
                if (flags.opt_symb) {
                    printf(", Eval time=%.3gs", info.t_el_eval[i]);
                }
                printf("\n");
            }
        }
    }

    // Finish:
    if (sim_successful) {
        deleteCircuit(&circ);
    }
    free_sim_info(&info);
    freePackage();
    bool out_ok = close_output(out);
    if (!out_ok) {
        fprintf(stderr, "ERROR: An error occurred when writing " OUT_FILE ".dot.\n");
    }
    norm_track_close();
    if (opt_infile) {
        fclose(input);
    }
    if (measure_output != stdout && measure_output != NULL) {
        fclose(measure_output);
    }

    /* A simulation that did not run is not a success. sim_file returns false
     * when no circuit was initialised (an empty or unreadable input, e.g. a
     * directory, which fopen happily opens in read mode), and sim_mosf_file
     * returns false for every MOSF parse or evaluation error - including the
     * ones it has already reported on stderr. Returning 0 in those cases made
     * a failed run indistinguishable from a successful one for anything
     * scripting MEDUSA. See issue #13. */
    return (sim_successful && out_ok && measure_ok) ? 0 : 1;
}