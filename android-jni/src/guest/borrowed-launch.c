#include <elf.h>
#include "domain_transport.h"

/* Keep the dispatcher in a DSO. Linking it into the executable would relax
 * Guest TLS accesses to fixed offsets from the Host's hardware TP. */
static const struct {
  Elf64_Nhdr header;
  char owner[4];
  Elf64_Word transport;
} service_note __attribute__((used, section(".note.gw.domain"), aligned(4))) = {
    .header = {.n_namesz = 4,
               .n_descsz = sizeof(Elf64_Word),
               .n_type = GW_DOMAIN_NOTE_TYPE},
    .owner = GW_DOMAIN_NOTE_OWNER,
    .transport = GW_DOMAIN_TRANSPORT_VERSION};

extern int gw_borrowed_service_main(int, char **);

int main(int argc, char **argv) {
  return gw_borrowed_service_main(argc, argv);
}
