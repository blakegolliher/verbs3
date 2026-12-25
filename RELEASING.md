# Releasing

GitHub builds the archive, but its runners have no RDMA NIC. So a release stays a draft until the exact
archive has passed on a real one.

1. Set the version in `CMakeLists.txt`. If a library in `packaging/versions.env` changed, update
   `THIRD_PARTY_NOTICES` too. Commit.
2. Tag and push: `git tag v0.2.1 && git push origin main v0.2.1`. The workflow builds the archive, checks it in
   clean containers, and creates a **draft** release.
3. On a host with a ConnectX NIC and a bucket with S3 over RDMA, download the archive **from the draft**:
   ```bash
   gh release download v0.2.1 --repo blakegolliher/verbs3 && sha256sum -c SHA256SUMS
   ```
4. Test that file where NVIDIA's libraries are not visible:
   ```bash
   packaging/test-on-nic.sh verbs3-0.2.1-linux-x86_64.tar.gz s3://mybucket/test/
   ```
   It must end with `ALL PASSED`. It runs `check` on every server address, `bench --compare`, and the
   correctness tests.
5. Run what that script leaves out, from a checkout of the tag. The first command copies 10 GiB with the binary of
   the archive, and needs 30 GiB of space in the scratch directory. The others are built from the source, so they test
   the engine, but not the archive:
   ```bash
   mkdir release && tar -xzf verbs3-0.2.1-linux-x86_64.tar.gz -C release --strip-components=1
   tests/store.sh release/verbs3 s3://mybucket/test /scratch/dir big
   cmake -S . -B build && cmake --build build -j --target faults_test revoked_test soak_test
   build/faults_test s3://mybucket/test/ && build/revoked_test s3://mybucket/test/ && build/soak_test s3://mybucket/test/ 600
   ```
6. Compare the throughput with the table in the README. Look into it if it is more than 3% lower.
7. Publish: `gh release edit v0.2.1 --draft=false`

If something fails, delete the draft and the tag, fix it, and start again with a new version number.

The tag holds everything that the GPL requires to rebuild the binary: the source, `packaging/`, and the
versions and checksums of the libraries that are linked in.
