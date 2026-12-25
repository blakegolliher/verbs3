# Releasing

GitHub builds the archive, but its runners have no RDMA NIC. So a release stays a draft until the exact
archive has passed on a real one.

1. Set the version in `CMakeLists.txt`. If a library in `packaging/versions.env` changed, update
   `THIRD_PARTY_NOTICES` too. Commit.
2. Tag and push: `git tag v0.3.0 && git push origin main v0.3.0`. The workflow builds the archive, checks it in
   clean containers, and creates a **draft** release.
3. On a host with a ConnectX NIC and a bucket with S3 over RDMA, check out the tag, and download the archive **from the
   draft** into that directory:
   ```bash
   git clone --branch v0.3.0 https://github.com/blakegolliher/verbs3 && cd verbs3
   gh release download v0.3.0 && sha256sum -c SHA256SUMS
   ```
4. Test that file where NVIDIA's libraries are not visible:
   ```bash
   packaging/test_on_nic.sh verbs3-0.3.0-linux-x86_64.tar.gz s3://mybucket/test/
   ```
   It must end with `ALL PASSED`. It runs `check` on every server address, `bench --compare`, and the
   correctness tests. They need 10 GiB of space in `/tmp`, or in the directory that `TMPDIR` names.
5. Run what that script leaves out. The first test copies 10 GiB with the binary of the archive, and needs 30 GiB of
   space in the scratch directory. The others are built from the source, so they test the engine, but not the archive.
   For that, the host needs the packages that `scripts/setup.sh` names. Name all NICs, because each one has to refuse
   late access to a buffer:
   ```bash
   mkdir release && tar -xzf verbs3-0.3.0-linux-x86_64.tar.gz -C release --strip-components=1
   tests/store.sh release/verbs3 s3://mybucket/test /scratch/dir big
   cmake -S . -B build && cmake --build build -j --target faults_test revoked_test soak_test
   build/faults_test s3://mybucket/test/ mlx5_0,mlx5_1
   build/revoked_test s3://mybucket/test/ mlx5_0,mlx5_1
   build/soak_test s3://mybucket/test/ 600 mlx5_0,mlx5_1
   ```
6. Compare the throughput with the table in the README. Look into it if it is more than 3% lower.
7. Publish: `gh release edit v0.3.0 --draft=false`

If something fails, delete the draft and the tag, fix it, and start again with a new version number.

The tag holds everything that the GPL requires to rebuild the binary: the source, `packaging/`, and the
versions and checksums of OpenSSL and curl. The C++ runtime of GCC comes from the packages of AlmaLinux 8. Their
versions are in the log of the job `archive`, at the start of the build.
